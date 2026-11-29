#include "engine/AudioEngine.h"

#include "engine/SpatialPanner.h"

#include "core/ModulationSource.h"

#include "core/rt/AtomicUtils.h"
#include "core/rt/RealtimeGuard.h"
#include "engine/Capture.h"
#include "engine/ProcessorNode.h"
#include "engine/dsp/ClipRenderer.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <thread>
#include <variant>

namespace dojo::engine
{
namespace
{
constexpr double kMasterGainRampSeconds = 0.050;
constexpr double kTrackGainRampSeconds = 0.030;
constexpr double kLoadSmoothingCoefficient = 0.1; // one-pole, ~10-block time constant
constexpr int kMidiBufferBytes = 16384;
/** MPE expression is sent at most this often (samples: ~2.7 ms at 48 kHz, as often as MPE
    controllers send), or 8 times a block for larger blocks. */
constexpr int kExpressionStepSamples = 128;

void clearOutputs(float* const* outputs, int numOutputs, int offset, int numSamples) noexcept
{
    for (int ch = 0; ch < numOutputs; ++ch)
        if (outputs[ch] != nullptr)
            std::fill_n(outputs[ch] + offset, numSamples, 0.0f);
}

void addAllNotesOff(juce::MidiBuffer& midi) noexcept
{
    for (int channel = 1; channel <= 16; ++channel)
    {
        midi.addEvent(juce::MidiMessage::controllerEvent(channel, 64, 0), 0); // sustain off
        midi.addEvent(juce::MidiMessage::allNotesOff(channel), 0);
    }
}
} // namespace

void SlotBuffers::allocate(int numChannels, int ringSamples, int blockSize)
{
    channels = std::clamp(numChannels, 2, kMaxChannels);
    delaySamples = std::clamp(ringSamples, 1, kMaxCompensationSamples);
    const int samples = std::max(1, blockSize);
    for (auto* buffer : {&main, &pre, &post, &inputScratch, &out})
        buffer->setSize(channels, samples, false, true, false);
    delay.setSize(channels, delaySamples, false, true, false);
    groupScratch.setSize(2, samples, false, true, false);
}

AudioEngine::AudioEngine(int numWorkerThreads)
    : workers_(numWorkerThreads)
{
    slots_.resize(static_cast<std::size_t>(kMaxTracks));
    clearModulation();
    for (auto& v : telemetry_.trackVolumes)
        v.store(std::numeric_limits<float>::quiet_NaN());
    for (auto& p : telemetry_.trackPans)
        p.store(std::numeric_limits<float>::quiet_NaN());
    for (auto& position : telemetry_.trackSpatial)
        for (auto& value : position)
            value.store(std::numeric_limits<float>::quiet_NaN());
    telemetry_.masterVolume.store(std::numeric_limits<float>::quiet_NaN());
}

AudioEngine::~AudioEngine()
{
    // By contract nothing is rendering any more, so this (message) thread may now act as the
    // consumer of the command queue and reclaim every graph the engine still owns.
    EngineCommand command;
    while (commands_.tryPop(command))
        if (const auto* swap = std::get_if<command::SwapGraph>(&command))
            delete swap->graph;

    releaseRetiredGraphs();

    for (std::size_t i = 0; i < retireBacklogSize_; ++i)
        delete retireBacklog_[i];

    delete graph_;
}

//==================================================================================================
// Lifecycle

void AudioEngine::prepare(double sampleRate, int maximumBlockSize, int numOutputChannels, int numInputChannels)
{
    jassert(sampleRate > 0.0 && maximumBlockSize > 0 && numOutputChannels >= 0);

    prepared_.store(false, std::memory_order_release);

    sampleRate_ = sampleRate;
    maxBlockSize_ = std::max(1, maximumBlockSize);
    numChannels_ = std::max(0, numOutputChannels);
    numInputs_ = std::clamp(numInputChannels, 0, kMaxInputChannels);

    // The only allocations in the engine's life cycle — done here, never on the audio thread.
    masterBus_.setSize(kMaxChannels, maxBlockSize_, false, true, false);
    masterScratch_.setSize(2, maxBlockSize_, false, true, false);
    virtualizerScratch_.setSize(2, maxBlockSize_, false, true, false);
    virtualizer_.prepare(sampleRate_);
    virtualizerDirty_ = true;
    deviceMatrixOutputs_ = -1;
    inputBus_.setSize(std::max(1, numInputs_), maxBlockSize_, false, true, false);
    masterMidi_.ensureSize(kMidiBufferBytes);
    liveBlock_.ensureSize(kMidiBufferBytes);

    for (std::size_t index = 0; index < slots_.size(); ++index)
    {
        // Every slot keeps the room it has been given (graphs swap more in, see SlotBuffers): two
        // channels and a full-length delay ring to begin with.
        auto& slot = slots_[index];
        const bool wide = slot.main.getNumChannels() > 2;
        const int channels = std::max(2, slot.main.getNumChannels());
        const int ring = wide ? std::max(1, slot.delay.getNumSamples()) : kMaxCompensationSamples;
        slot.main.setSize(channels, maxBlockSize_, false, true, false);
        slot.pre.setSize(channels, maxBlockSize_, false, true, false);
        slot.post.setSize(channels, maxBlockSize_, false, true, false);
        slot.inputScratch.setSize(channels, maxBlockSize_, false, true, false);
        slot.midi.ensureSize(kMidiBufferBytes);
        if (slot.delay.getNumSamples() != ring || slot.delay.getNumChannels() != channels)
            slot.delay.setSize(channels, ring, false, true, false);
        if (wide)
        {
            slot.out.setSize(channels, maxBlockSize_, false, true, false);
            slot.groupScratch.setSize(2, maxBlockSize_, false, true, false);
        }
        publishSlotCapacity(static_cast<int>(index));
        slot.matrixValid = false;
        slot.delay.clear();
        slot.delayWrite = 0;
        slot.currentDelay = 0;
        slot.gainLeft.reset(sampleRate_, kTrackGainRampSeconds);
        slot.gainRight.reset(sampleRate_, kTrackGainRampSeconds);
        slot.postGain.reset(sampleRate_, kTrackGainRampSeconds);
        slot.postGain.setCurrentAndTargetValue(1.0);
        slot.trackId = 0;
    }

    masterGain_.reset(sampleRate_, kMasterGainRampSeconds);
    masterFaderGain_.reset(sampleRate_, kMasterGainRampSeconds);
    masterFaderGain_.setCurrentAndTargetValue(1.0);
    masterGain_.setCurrentAndTargetValue(masterGainTarget_);
    testTone_.prepare(sampleRate_);
    smoothedLoad_ = 0.0;
    updatePlayHead();

    publishedSampleRate_.store(sampleRate_, std::memory_order_relaxed);
    publishedBlockSize_.store(maxBlockSize_, std::memory_order_relaxed);

    if (onPrepare)
        onPrepare(sampleRate_, maxBlockSize_);

    prepared_.store(true, std::memory_order_release);
}

void AudioEngine::release() noexcept
{
    prepared_.store(false, std::memory_order_release);
    telemetry_.playing.store(false, std::memory_order_relaxed);
}

//==================================================================================================
// Message thread

bool AudioEngine::post(const EngineCommand& command) noexcept
{
    // Single-producer queue: every post must come from the same (message) thread.
    jassert(commandProducer_.isOwnedByCallingThread());
    return commands_.tryPush(command);
}

TelemetrySnapshot AudioEngine::collectTelemetry() noexcept
{
    TelemetrySnapshot snapshot;
    snapshot.masterPeakLeft = telemetry_.masterPeakLeft.exchange(0.0f, std::memory_order_acq_rel);
    snapshot.masterPeakRight = telemetry_.masterPeakRight.exchange(0.0f, std::memory_order_acq_rel);
    snapshot.masterChannels = telemetry_.masterChannels.load(std::memory_order_relaxed);
    snapshot.surroundRendering = static_cast<SurroundRendering>(telemetry_.surroundRendering.load(std::memory_order_relaxed));
    for (std::size_t ch = 0; ch < snapshot.masterPeaks.size(); ++ch)
        snapshot.masterPeaks[ch] = telemetry_.masterPeaks[ch].exchange(0.0f, std::memory_order_acq_rel);
    snapshot.dspLoad = telemetry_.dspLoad.load(std::memory_order_relaxed);
    snapshot.dspLoadPeak = telemetry_.dspLoadPeak.exchange(0.0f, std::memory_order_acq_rel);
    snapshot.playheadSamples = telemetry_.playheadSamples.load(std::memory_order_relaxed);
    snapshot.playheadSeconds = telemetry_.playheadSeconds.load(std::memory_order_relaxed);
    snapshot.playing = telemetry_.playing.load(std::memory_order_relaxed);
    snapshot.stoppedAtEnd = telemetry_.stoppedAtEnd.load(std::memory_order_relaxed);
    snapshot.processedBlocks = telemetry_.processedBlocks.load(std::memory_order_relaxed);
    snapshot.clippedSamples = telemetry_.clippedSamples.load(std::memory_order_relaxed);
    snapshot.captureActive = telemetry_.captureActive.load(std::memory_order_acquire);
    return snapshot;
}

StereoPeak AudioEngine::collectTrackPeak(int slot) noexcept
{
    if (slot < 0 || slot >= kMaxTracks)
        return {};

    const auto index = static_cast<std::size_t>(slot) * kMaxChannels;
    return {telemetry_.trackPeaks[index].exchange(0.0f, std::memory_order_acq_rel),
            telemetry_.trackPeaks[index + 1].exchange(0.0f, std::memory_order_acq_rel)};
}

ChannelPeaks AudioEngine::collectTrackPeaks(int slot) noexcept
{
    ChannelPeaks peaks;
    if (slot < 0 || slot >= kMaxTracks)
        return peaks;

    const auto index = static_cast<std::size_t>(slot) * kMaxChannels;
    for (std::size_t ch = 0; ch < static_cast<std::size_t>(kMaxChannels); ++ch)
        peaks.peak[ch] = telemetry_.trackPeaks[index + ch].exchange(0.0f, std::memory_order_acq_rel);
    return peaks;
}

float AudioEngine::collectSurfacePeak(int slot) noexcept
{
    return slot >= 0 && slot < kMaxTracks ? telemetry_.surfacePeaks[static_cast<std::size_t>(slot)].exchange(0.0f, std::memory_order_acq_rel) : 0.0f;
}

AudioEngine::SlotCapacity AudioEngine::getSlotCapacity(int slot) const noexcept
{
    if (slot < 0 || slot >= kMaxTracks)
        return {};
    const auto index = static_cast<std::size_t>(slot);
    return {std::max(2, slotChannels_[index].load(std::memory_order_acquire)),
            std::max(1, slotDelaySamples_[index].load(std::memory_order_acquire))};
}

void AudioEngine::publishSlotCapacity(int slot) noexcept
{
    if (slot < 0 || slot >= kMaxTracks)
        return;
    const auto& state = slots_[static_cast<std::size_t>(slot)];
    slotChannels_[static_cast<std::size_t>(slot)].store(state.main.getNumChannels(), std::memory_order_release);
    slotDelaySamples_[static_cast<std::size_t>(slot)].store(state.delay.getNumSamples(), std::memory_order_release);
}

float AudioEngine::collectInputPeak(int channel) noexcept
{
    if (channel < 0 || channel >= kMaxInputChannels)
        return 0.0f;
    return telemetry_.inputPeaks[static_cast<std::size_t>(channel)].exchange(0.0f, std::memory_order_acq_rel);
}

void AudioEngine::releaseRetiredGraphs() noexcept
{
    RenderGraph* graph = nullptr;
    while (retiredGraphs_.tryPop(graph))
        delete graph;
}

//==================================================================================================
// Offline rendering

bool AudioEngine::beginOfflineRender(int timeoutMs)
{
    // Dekker-style hand-over (sequentially consistent): either a live callback that is starting now
    // sees the request and bails out, or we see it running and wait for it to finish.
    offlineRequested_.store(true);

    const auto deadline = juce::Time::getMillisecondCounter() + static_cast<juce::uint32>(timeoutMs);
    bool idle = !liveCallbackActive_.load();
    while (!idle && juce::Time::getMillisecondCounter() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        idle = !liveCallbackActive_.load();
    }

    if (!idle)
    {
        offlineRequested_.store(false);
        return false;
    }

    offlineActive_.store(true, std::memory_order_release);
    return true;
}

void AudioEngine::renderOffline(float* const* outputs, int numOutputs, int numSamples) noexcept
{
    const rt::ScopedRealtimeSection realtimeSection;
    const juce::ScopedNoDenormals noDenormals;

    if (numSamples <= 0)
        return;

    if (maxBlockSize_ <= 0 || sampleRate_ <= 0.0)
    {
        clearOutputs(outputs, numOutputs, 0, numSamples);
        return;
    }

    renderBlock(nullptr, 0, outputs, numOutputs, numSamples);
}

void AudioEngine::setOfflineTransport(double positionSeconds, bool playing, bool ignoreLoop) noexcept
{
    if (!offlineActive_.load(std::memory_order_acquire))
        return;
    positionSeconds_ = std::max(0.0, positionSeconds);
    playing_ = playing;
    stoppedAtEnd_ = false;
    ignoreLoop_ = ignoreLoop;
    panicAll();
    telemetry_.playheadSeconds.store(positionSeconds_, std::memory_order_relaxed);
    telemetry_.playing.store(playing_, std::memory_order_relaxed);
}

void AudioEngine::applyCommandsOffline() noexcept
{
    if (offlineActive_.load(std::memory_order_acquire))
        applyPendingCommands();
}

void AudioEngine::endOfflineRender()
{
    offlineActive_.store(false, std::memory_order_release);
    offlineRequested_.store(false, std::memory_order_release);
}

//==================================================================================================
// Audio thread — THE AUDIO CALLBACK ENTRY POINT.
//
// Everything reachable from here must be real-time safe: no allocation/free, no locks, no blocking
// I/O, no logging, no UI calls, no unbounded loops.

void AudioEngine::process(const float* const* inputs, int numInputs, float* const* outputs, int numOutputs,
                          int numSamples) noexcept
{
    const rt::ScopedRealtimeSection realtimeSection; // arms the allocation trap for this thread
    const juce::ScopedNoDenormals noDenormals;        // FTZ/DAZ: denormals can cost 100x CPU
    const auto callbackStart = Clock::now();

    if (numSamples <= 0)
        return;

    liveCallbackActive_.store(true);
    if (offlineRequested_.load())
    {
        // An export thread is rendering: stay silent and keep our hands off all engine state.
        liveCallbackActive_.store(false);
        clearOutputs(outputs, numOutputs, 0, numSamples);
        return;
    }

    if (!prepared_.load(std::memory_order_acquire))
    {
        liveCallbackActive_.store(false);
        clearOutputs(outputs, numOutputs, 0, numSamples);
        return;
    }

    renderBlock(inputs, numInputs, outputs, numOutputs, numSamples);
    preview_.addTo(outputs, numOutputs, numSamples); // after the mix: never metered, recorded or exported
    publishLoad(Clock::now() - callbackStart, numSamples);
    liveCallbackActive_.store(false);
}

void AudioEngine::renderBlock(const float* const* inputs, int numInputs, float* const* outputs, int numOutputs,
                              int numSamples) noexcept
{
    applyPendingCommands();

    // Hand back any retired graphs that did not fit in the return queue last time.
    while (retireBacklogSize_ > 0 && retiredGraphs_.tryPush(retireBacklog_[retireBacklogSize_ - 1]))
        --retireBacklogSize_;

    // Live MIDI: drain everything that arrived since the last callback (placed at the block start of
    // the first sub-block only).
    liveBlock_.clear();
    liveBlockPending_ = true;
    numTargetedMidi_ = 0;
    LiveMidiEvent event;
    while (liveMidi_.pop(event))
    {
        if (event.trackId != 0)
        {
            // A previewed note: for its track only, and never recorded.
            if (numTargetedMidi_ < kMaxTargetedMidi)
                targetedMidi_[static_cast<std::size_t>(numTargetedMidi_++)] = event;
            continue;
        }
        liveBlock_.addEvent(event.data, event.size, 0);

        if (capture_ != nullptr && capture_->captureMidi && playing_)
        {
            const int index = capture_->midiCount.load(std::memory_order_relaxed);
            if (index < static_cast<int>(capture_->midiEvents.size()))
            {
                auto& captured = capture_->midiEvents[static_cast<std::size_t>(index)];
                captured.seconds = positionSeconds_;
                std::copy_n(event.data, event.size, captured.data);
                captured.size = event.size;
                captured.pass = capture_->loopPasses.load(std::memory_order_relaxed);
                capture_->midiCount.store(index + 1, std::memory_order_release);
            }
        }
    }

    for (int offset = 0; offset < numSamples;)
    {
        int subBlock = std::min(numSamples - offset, maxBlockSize_);
        bool wraps = false;
        bool reachesEnd = false;

        const bool loopSuspended = ignoreLoop_ || (capture_ != nullptr && capture_->suspendLoop);
        const bool loopWillWrap =
            playing_ && loopEnabled_ && !loopSuspended && loopEnd_ > loopStart_ + 0.001 && positionSeconds_ < loopEnd_;
        if (loopWillWrap)
        {
            const double secondsPerSample = speed_ / sampleRate_;
            const double samplesToLoopEnd = (loopEnd_ - positionSeconds_) / secondsPerSample;
            if (samplesToLoopEnd <= static_cast<double>(subBlock))
            {
                subBlock = std::max(1, static_cast<int>(std::ceil(samplesToLoopEnd - 1.0e-9)));
                wraps = true;
            }
        }

        // Stop at the end of the arrangement: only when playback crosses it (starting beyond the
        // end plays on), never while a loop wraps, while capturing or in an offline render.
        const double end = graph_ != nullptr ? graph_->arrangementEnd : 0.0;
        if (playing_ && stopAtEnd_ && !loopWillWrap && capture_ == nullptr && !offlineActive_.load(std::memory_order_relaxed) &&
            end > 0.0 && positionSeconds_ < end)
        {
            const double secondsPerSample = speed_ / sampleRate_;
            const double samplesToEnd = (end - positionSeconds_) / secondsPerSample;
            if (samplesToEnd <= static_cast<double>(subBlock))
            {
                subBlock = std::max(1, static_cast<int>(std::ceil(samplesToEnd - 1.0e-9)));
                reachesEnd = true;
            }
        }

        // Device inputs for this sub-block, as 64-bit (monitoring + capture).
        for (int ch = 0; ch < numInputs_; ++ch)
        {
            Sample* dest = inputBus_.getWritePointer(ch);
            const float* source = (inputs != nullptr && ch < numInputs) ? inputs[ch] : nullptr;
            float peak = 0.0f;

            if (source == nullptr)
            {
                std::fill_n(dest, subBlock, 0.0);
                continue;
            }

            for (int i = 0; i < subBlock; ++i)
            {
                const float value = source[offset + i];
                dest[i] = static_cast<Sample>(value);
                peak = std::max(peak, std::abs(value));
            }

            rt::atomicStoreMax(telemetry_.inputPeaks[static_cast<std::size_t>(ch)], peak);
        }

        renderSubBlock(offset, outputs, numOutputs, offset, subBlock);

        if (wraps)
        {
            positionSeconds_ = loopStart_ + std::max(0.0, positionSeconds_ - loopEnd_);
            panicAll();
            if (capture_ != nullptr) // loop recording: the next pass begins
                capture_->loopPasses.fetch_add(1, std::memory_order_release);
        }
        else if (reachesEnd)
        {
            playing_ = false;
            positionSeconds_ = end;
            stoppedAtEnd_ = true; // the next play starts from the beginning
            panicAll();
        }

        offset += subBlock;
    }

    telemetry_.playheadSeconds.store(positionSeconds_, std::memory_order_relaxed);
    telemetry_.playheadSamples.store(static_cast<SampleCount>(std::llround(positionSeconds_ * sampleRate_)),
                                     std::memory_order_relaxed);
    telemetry_.playing.store(playing_, std::memory_order_relaxed);
    telemetry_.stoppedAtEnd.store(stoppedAtEnd_, std::memory_order_relaxed);
    telemetry_.processedBlocks.fetch_add(1, std::memory_order_relaxed);
    epoch_.fetch_add(1, std::memory_order_acq_rel);
}

void AudioEngine::renderSubBlock(int /*inputOffset*/, float* const* outputs, int numOutputs, int offset,
                                 int numSamples) noexcept
{
    blockStartSeconds_ = positionSeconds_;
    secondsPerSample_ = speed_ / sampleRate_;
    currentNumSamples_ = numSamples;
    updatePlayHead();

    masterBus_.clear(0, numSamples);
    applyModulators(numSamples);

    if (graph_ != nullptr)
    {
        // HW Inserts: the sound card's inputs for this sub-block (none in an offline render).
        if (!graph_->hardwareIo.empty())
        {
            HardwarePorts ports;
            ports.live = !offlineActive_.load(std::memory_order_relaxed);
            ports.inputs = ports.live ? inputBus_.getArrayOfReadPointers() : nullptr;
            ports.numInputs = ports.live ? numInputs_ : 0;
            ports.numOutputs = ports.live ? numOutputs : 0;
            ports.bufferSize = maxBlockSize_;
            ports.reportedLatency = deviceLatency_.load(std::memory_order_relaxed);
            for (auto* io : graph_->hardwareIo)
                io->setHardwarePorts(ports);
        }

        for (const auto& level : graph_->levels)
        {
            currentLevel_ = &level;
            workers_.run(static_cast<int>(level.size()), &AudioEngine::processTrackTask, this);
        }

        renderMaster(numSamples);
    }

    if (graph_ != nullptr)
        testTone_.addTo(masterBus_, numSamples, graph_->masterLayout.indexOf(Speaker::left), graph_->masterLayout.indexOf(Speaker::right));
    else
        testTone_.addTo(masterBus_, numSamples);

    // Master gain (graph value, automation or a modulator), smoothed.
    if (graph_ != nullptr && !std::isnan(modulatedMaster_))
        masterGain_.setTargetValue(modulatedMaster_);
    else if (graph_ != nullptr && !graph_->masterVolumeAutomation.isEmpty())
        masterGain_.setTargetValue(automationToGain(graph_->masterVolumeAutomation.valueAt(automationTime(graph_->masterVolumeLatency))));
    const bool masterMoved = graph_ != nullptr && (!std::isnan(modulatedMaster_) || !graph_->masterVolumeAutomation.isEmpty());
    telemetry_.masterVolume.store(masterMoved ? static_cast<float>(masterGain_.getTargetValue()) : std::numeric_limits<float>::quiet_NaN(),
                                  std::memory_order_relaxed);

    const int numMaster = masterChannels();
    if (!masterGain_.isSmoothing())
    {
        for (int ch = 0; ch < numMaster; ++ch)
            masterBus_.applyGain(ch, 0, numSamples, masterGain_.getTargetValue());
    }
    else
    {
        auto* const* channels = masterBus_.getArrayOfWritePointers();
        for (int i = 0; i < numSamples; ++i)
        {
            const Sample gain = masterGain_.getNextValue();
            for (int ch = 0; ch < numMaster; ++ch)
                channels[ch][i] *= gain;
        }
    }

    if (graph_ != nullptr && graph_->hasMasterFader)
        applyMasterFader(numSamples);
    sumMasterToMono(numSamples); // (what the master's devices made wide, and the test tone: one channel)

    if (capture_ != nullptr && (playing_ || !capture_->onlyWhilePlaying))
    {
        captureInputs(0, numSamples);

        if (capture_->master != nullptr)
        {
            if (capture_->master->getNumChannels() >= numMaster || graph_ == nullptr
                || (graph_->masterMono && capture_->master->getNumChannels() == 1))
                capture_->master->write(masterBus_.getArrayOfReadPointers(), numMaster, numSamples); // (mono: both sides are the same)
            else
            {
                // A stereo file of a surround master (e.g. MP3): its fold-down.
                foldDown(masterBus_, numMaster, graph_->masterFoldDown, masterScratch_, numSamples);
                capture_->master->write(masterScratch_.getArrayOfReadPointers(), 2, numSamples);
            }
        }

        if (telemetry_.captureStartSeconds.load(std::memory_order_relaxed) < 0.0)
            telemetry_.captureStartSeconds.store(blockStartSeconds_, std::memory_order_release);
    }

    writeOutputsAndMeter(outputs, numOutputs, offset, numSamples);
    // What HW Inserts sent out to their hardware, on top of the mix (never into an offline render).
    if (graph_ != nullptr && !offlineActive_.load(std::memory_order_relaxed))
        for (auto* io : graph_->hardwareIo)
            io->addSends(outputs, numOutputs, offset, numSamples);
    liveBlockPending_ = false;

    if (playing_)
        positionSeconds_ += static_cast<double>(numSamples) * secondsPerSample_;
}

//==================================================================================================
// Commands

void AudioEngine::applyPendingCommands() noexcept
{
    // Bounded: at most one queue's worth of commands per block.
    commands_.drain([this](const EngineCommand& command) noexcept
                    { std::visit([this](const auto& cmd) noexcept { handle(cmd); }, command); },
                    commands_.capacity());
}

void AudioEngine::handle(const command::SetPlaying& cmd) noexcept
{
    if (playing_ && !cmd.shouldPlay)
        panicAll();
    // After stopping at the end of the arrangement, playing again starts from the beginning (but a
    // recording starts where the playhead is: it may extend the song).
    if (cmd.shouldPlay && !playing_ && stoppedAtEnd_ && capture_ == nullptr)
        positionSeconds_ = 0.0;
    if (cmd.shouldPlay)
        stoppedAtEnd_ = false;
    playing_ = cmd.shouldPlay;
}

void AudioEngine::handle(const command::Locate& cmd) noexcept
{
    const double rate = sampleRate_ > 0.0 ? sampleRate_ : 48000.0;
    positionSeconds_ = std::max(0.0, static_cast<double>(cmd.positionSamples) / rate);
    stoppedAtEnd_ = false; // the user put the playhead somewhere: play from there
    panicAll();
}

void AudioEngine::handle(const command::SetMasterGain& cmd) noexcept
{
    masterGainTarget_ = std::clamp(cmd.linearGain, 0.0, 4.0); // hard ceiling: +12 dB
    masterGain_.setTargetValue(masterGainTarget_);
}

void AudioEngine::handle(const command::SetTestTone& cmd) noexcept
{
    testTone_.setParameters(cmd.enabled, cmd.frequencyHz, cmd.linearGain);
}

void AudioEngine::handle(const command::SetLoop& cmd) noexcept
{
    loopEnabled_ = cmd.enabled;
    loopStart_ = std::max(0.0, cmd.startSeconds);
    loopEnd_ = std::max(loopStart_, cmd.endSeconds);
}

void AudioEngine::handle(const command::SetSpeed& cmd) noexcept
{
    speed_ = std::clamp(cmd.rate, 0.25, 4.0);
}

void AudioEngine::handle(const command::SetSurroundMonitoring& cmd) noexcept
{
    surround_ = cmd;
    virtualizerDirty_ = true;
    deviceMatrixOutputs_ = -1;
}

void AudioEngine::handle(const command::SetStopAtEnd& cmd) noexcept
{
    stopAtEnd_ = cmd.enabled;
    if (!cmd.enabled)
        stoppedAtEnd_ = false;
}

void AudioEngine::handle(const command::SwapGraph& cmd) noexcept
{
    RenderGraph* const previous = graph_;
    graph_ = cmd.graph;
    clearModulation();

    if (graph_ != nullptr)
    {
        // Room for slots that need more: swap it in (moves, no allocation). The old buffers stay
        // in the graph and are freed with it on the message thread.
        for (auto& room : graph_->slotBuffers)
        {
            if (room.slot < 0 || room.slot >= kMaxTracks || room.main.getNumSamples() < maxBlockSize_)
                continue; // (sized before the device changed: the next graph brings new room)
            auto& slot = slots_[static_cast<std::size_t>(room.slot)];
            if (slot.main.getNumChannels() >= room.channels && slot.delay.getNumChannels() >= room.channels
                && slot.delay.getNumSamples() >= room.delaySamples && slot.out.getNumChannels() >= room.channels)
                continue;
            std::swap(slot.main, room.main);
            std::swap(slot.pre, room.pre);
            std::swap(slot.post, room.post);
            std::swap(slot.inputScratch, room.inputScratch);
            std::swap(slot.delay, room.delay);
            std::swap(slot.out, room.out);
            std::swap(slot.groupScratch, room.groupScratch);
            slot.delayWrite = 0;
            slot.currentDelay = 0;
            slot.matrixValid = false;
            publishSlotCapacity(room.slot);
        }

        masterGainTarget_ = std::clamp(graph_->masterGain, 0.0, 4.0);
        masterGain_.setTargetValue(masterGainTarget_);
        telemetry_.appliedGraphSerial.store(graph_->serial, std::memory_order_release);

        if (graph_->hasTransportSettings)
        {
            speed_ = std::clamp(graph_->speed, 0.25, 4.0);
            loopEnabled_ = graph_->loopEnabled;
            loopStart_ = std::max(0.0, graph_->loopStart);
            loopEnd_ = std::max(loopStart_, graph_->loopEnd);
        }
    }

    retire(previous);
}

void AudioEngine::handle(const command::StartCapture& cmd) noexcept
{
    capture_ = cmd.session;
    telemetry_.captureStartSeconds.store(-1.0, std::memory_order_release);
    telemetry_.captureActive.store(capture_ != nullptr, std::memory_order_release);
}

void AudioEngine::handle(const command::StopCapture&) noexcept
{
    capture_ = nullptr;
    telemetry_.captureActive.store(false, std::memory_order_release);
    telemetry_.captureStops.fetch_add(1, std::memory_order_acq_rel);
}

void AudioEngine::retire(RenderGraph* graph) noexcept
{
    if (graph == nullptr)
        return;

    if (retiredGraphs_.tryPush(graph))
        return;

    if (retireBacklogSize_ < retireBacklog_.size())
        retireBacklog_[retireBacklogSize_++] = graph;
    // else: unreachable in practice (EngineController keeps at most one graph in flight). Leaking is
    // the only real-time-safe option left, and it is preferable to freeing memory on this thread.
}

void AudioEngine::panicAll() noexcept
{
    for (auto& slot : slots_)
        slot.panic = true;
}

//==================================================================================================
// Tracks (run on the audio thread and the worker threads; each task touches only its own slot,
// and reads slots of earlier levels)

void AudioEngine::processTrackTask(void* context, int taskIndex) noexcept
{
    auto* self = static_cast<AudioEngine*>(context);
    self->processTrack((*self->currentLevel_)[static_cast<std::size_t>(taskIndex)]);
}

void AudioEngine::processTrack(int graphIndex) noexcept
{
    const auto& track = graph_->tracks[static_cast<std::size_t>(graphIndex)];
    if (track.slot < 0 || track.slot >= kMaxTracks)
        return;

    auto& slot = slots_[static_cast<std::size_t>(track.slot)];
    const int numSamples = currentNumSamples_;

    if (slot.trackId != track.trackId)
    {
        // A different track now owns this slot: start clean.
        slot.trackId = track.trackId;
        slot.delay.clear();
        slot.delayWrite = 0;
        slot.currentDelay = track.compensationDelay;
        slot.gainLeft.setCurrentAndTargetValue(0.0);
        slot.gainRight.setCurrentAndTargetValue(0.0);
        slot.postGain.setCurrentAndTargetValue(track.hasPostFader && track.postAudible ? track.postVolume : 1.0);
        slot.matrixValid = false;
        slot.panic = true;
    }

    if (slot.main.getNumChannels() < track.bufferChannels || slot.delay.getNumChannels() < track.outputLayout.numChannels)
    {
        slot.main.clear(); // (its room has not arrived: silent rather than wrong)
        return;
    }

    slot.main.clear(0, numSamples);
    slot.midi.clear();

    if (slot.panic)
    {
        addAllNotesOff(slot.midi);
        slot.panic = false;
    }

    applyParameterAutomation(track.parameterLanes);

    switch (track.kind)
    {
    case TrackKind::audio:
        renderAudioTrackSources(track, slot);
        break;

    case TrackKind::instrument:
        if (playing_)
            renderMidiClips(track, slot);
        if (track.receivesLiveMidi && liveBlockPending_)
            slot.midi.addEvents(liveBlock_, 0, numSamples, 0);
        addTargetedMidi(track.trackId, slot.midi);
        // MIDI tracks routed here (rendered in an earlier level), unless muted.
        for (const int source : track.midiSources)
        {
            const auto& sourceTrack = graph_->tracks[static_cast<std::size_t>(source)];
            if (sourceTrack.audible)
                slot.midi.addEvents(slots_[static_cast<std::size_t>(sourceTrack.slot)].midi, 0, numSamples, 0);
        }
        break;

    case TrackKind::midi:
        // MIDI only: its instrument track picks it up from this slot.
        if (playing_)
            renderMidiClips(track, slot);
        if (track.receivesLiveMidi && liveBlockPending_)
            slot.midi.addEvents(liveBlock_, 0, numSamples, 0);
        addTargetedMidi(track.trackId, slot.midi);
        break;

    case TrackKind::vca:
    case TrackKind::masterFader:
    case TrackKind::video:
        break; // control and video tracks: never in the render graph

    case TrackKind::bus:
        sumBusSources(track, slot);
        break;
    }

    if (track.mono)
    {
        // A mono track carries one signal: fold whatever its sources produced (e.g. a stereo clip).
        Sample* left = slot.main.getWritePointer(0);
        Sample* right = slot.main.getWritePointer(1);
        for (int i = 0; i < numSamples; ++i)
            left[i] = right[i] = 0.5 * (left[i] + right[i]);
    }

    runChain(track.devices, slot.main, track.layout.numChannels, track.groups, slot.midi, &slot.groupScratch);

    if (track.needsPreFaderCopy)
    {
        // Pre-fader sends ignore the fader, but not mute/solo (a muted track must not leak into a
        // reverb bus).
        for (int ch = 0; ch < track.layout.numChannels; ++ch)
        {
            if (track.audible)
                slot.pre.copyFrom(ch, 0, slot.main, ch, 0, numSamples);
            else
                slot.pre.clear(ch, 0, numSamples);
        }
    }

    applyFader(track, slot);
    if (track.hasPostFader)
        applyPostFader(track, slot);
    // (a spectrum display may be watching this track's sound)
    taps_.write(track.trackId, slot.main.getArrayOfReadPointers(), std::min(track.outputLayout.numChannels, slot.main.getNumChannels()), numSamples);
    if (track.needsPostFaderCopy)
    {
        // Post-fader sends leave before the compensation delay (their busses align them).
        for (int ch = 0; ch < std::min(track.outputLayout.numChannels, slot.post.getNumChannels()); ++ch)
            slot.post.copyFrom(ch, 0, slot.main, ch, 0, numSamples);
    }
    applyCompensationDelay(track, slot);

    if (capture_ != nullptr && (playing_ || !capture_->onlyWhilePlaying))
        if (auto* stream = capture_->trackOutputs[static_cast<std::size_t>(track.slot)])
        {
            if (stream->getNumChannels() == 1 && track.outputLayout.numChannels == 2)
                stream->writeAveraged(slot.main.getArrayOfReadPointers(), 2, numSamples); // (a stem into a mono master)
            else if (stream->getNumChannels() >= track.outputLayout.numChannels || slot.groupScratch.getNumChannels() < 2)
                stream->write(slot.main.getArrayOfReadPointers(), track.outputLayout.numChannels, numSamples);
            else
            {
                foldDown(slot.main, track.outputLayout.numChannels, conversionMatrix(track.outputLayout, ChannelLayout::stereo()),
                         slot.groupScratch, numSamples);
                if (stream->getNumChannels() == 1)
                    stream->writeAveraged(slot.groupScratch.getArrayOfReadPointers(), 2, numSamples);
                else
                    stream->write(slot.groupScratch.getArrayOfReadPointers(), 2, numSamples);
            }
        }
}

void AudioEngine::renderAudioClips(const RenderTrack& track, SlotState& slot) noexcept
{
    const int numSamples = currentNumSamples_;
    const double blockEnd = blockStartSeconds_ + numSamples * secondsPerSample_;
    auto* const* channels = slot.main.getArrayOfWritePointers();
    const int numChannels = std::min(track.layout.numChannels, slot.main.getNumChannels());

    for (const auto& clip : track.clips)
    {
        if (clip.startSeconds >= blockEnd)
            break; // clips are sorted by start: nothing later can overlap this block
        if (clip.endSeconds <= blockStartSeconds_)
            continue;

        dsp::renderClip(clip, blockStartSeconds_, secondsPerSample_, numSamples, channels, numChannels);
    }
}

void AudioEngine::addTargetedMidi(std::uint32_t trackId, juce::MidiBuffer& midi) const noexcept
{
    if (!liveBlockPending_)
        return;
    for (int i = 0; i < numTargetedMidi_; ++i)
    {
        const auto& event = targetedMidi_[static_cast<std::size_t>(i)];
        if (event.trackId == trackId)
            midi.addEvent(event.data, event.size, 0);
    }
}

void AudioEngine::renderMidiClips(const RenderTrack& track, SlotState& slot) noexcept
{
    const int numSamples = currentNumSamples_;
    const double t0 = blockStartSeconds_;
    const double t1 = t0 + numSamples * secondsPerSample_;
    const auto& map = *graph_->tempoMap;

    const auto offsetOf = [&](double seconds)
    {
        const auto offset = static_cast<int>(std::floor((seconds - t0) / secondsPerSample_));
        return std::clamp(offset, 0, numSamples - 1);
    };

    // MPE: a note's curve at `beat` (beats from its start), and the values sent for it.
    const auto curveAt = [](const RenderMidiClip& clip, std::uint32_t first, std::uint32_t count, double beat) noexcept
    {
        if (count == 0 || first + count > clip.expression.size())
            return 0.0;
        const auto* points = clip.expression.data() + first;
        if (beat <= points[0].beat)
            return static_cast<double>(points[0].value);
        for (std::uint32_t i = 1; i < count; ++i)
            if (beat < points[i].beat)
            {
                const double span = points[i].beat - points[i - 1].beat;
                const double a = points[i - 1].value, b = points[i].value;
                return span > 1.0e-12 ? a + (b - a) * (beat - points[i - 1].beat) / span : b;
            }
        return static_cast<double>(points[count - 1].value);
    };
    const auto bendValue = [](double semitones) noexcept
    { return juce::jlimit(0, 16383, 8192 + juce::roundToInt(semitones / kMpePitchBendRange * 8192.0)); };
    const auto sevenBit = [](double value) noexcept { return juce::jlimit(0, 127, juce::roundToInt(value * 127.0)); };

    // One clip (or one iteration of a looped one) from clipStart to clipEnd.
    const auto schedule = [&](const RenderMidiClip& clip, double clipStart, double clipEnd)
    {
        // Content beats follow the tempo map (ramps included), `rate` x as fast (per-track speed).
        const double rate = clip.rate > 0.0 ? clip.rate : 1.0;
        const double startBeat = map.beatAt(clipStart);
        const auto beatAt = [&](double seconds)
        { return clip.contentStartBeat + (map.beatAt(seconds) - startBeat) * rate; };
        const auto timeOf = [&](double beat)
        { return map.secondsAt(startBeat + (beat - clip.contentStartBeat) / rate); };

        const double beginBeat = beatAt(std::max(t0, clipStart));
        const double endBeat = beatAt(std::min(t1, clipEnd));
        const double clipEndBeat = beatAt(clipEnd);
        const bool clipEndsInBlock = clipEnd <= t1;

        // Note-offs first, so a note re-struck at the same sample is released before it restarts.
        for (const auto& note : clip.notes)
        {
            if (note.startBeat < clip.contentStartBeat || note.startBeat >= clipEndBeat)
                continue;

            const double offBeat = std::min(note.endBeat, clipEndBeat);
            const bool inBlock = offBeat >= beginBeat && (offBeat < endBeat || (clipEndsInBlock && offBeat <= endBeat + 1.0e-9));
            if (inBlock)
                slot.midi.addEvent(juce::MidiMessage::noteOff(note.channel, note.note),
                                   clipEndsInBlock && offBeat >= endBeat - 1.0e-9 ? numSamples - 1 : offsetOf(timeOf(offBeat)));
        }

        // Note-ons. MPE: the note's channel gets its starting expression first (pitch bend,
        // pressure, slide), poly aftertouch just after it (a note-on resets its key pressure).
        for (const auto& note : clip.notes)
        {
            if (note.startBeat >= endBeat)
                break;
            if (note.startBeat < beginBeat || note.startBeat < clip.contentStartBeat)
                continue;

            const int offset = offsetOf(timeOf(note.startBeat));
            int pressure = 0;
            if (clip.mpe)
            {
                pressure = sevenBit(curveAt(clip, note.pressureFirst, note.pressureCount, 0.0));
                slot.midi.addEvent(juce::MidiMessage::pitchWheel(note.channel, bendValue(curveAt(clip, note.pitchFirst, note.pitchCount, 0.0))), offset);
                slot.midi.addEvent(juce::MidiMessage::channelPressureChange(note.channel, pressure), offset);
                slot.midi.addEvent(juce::MidiMessage::controllerEvent(note.channel, 74, sevenBit(curveAt(clip, note.slideFirst, note.slideCount, 0.0))),
                                   offset);
            }
            slot.midi.addEvent(juce::MidiMessage::noteOn(note.channel, note.note, note.velocity), offset);
            if (clip.mpe && pressure > 0)
                slot.midi.addEvent(juce::MidiMessage::aftertouchChange(note.channel, note.note, pressure), offset);
        }

        // MPE: the curves, every step (aligned to the timeline, at most ~8 a block), where they
        // changed since the step before.
        if (clip.mpe)
        {
            const double stepSeconds = std::max(kExpressionStepSamples, numSamples / 8) * secondsPerSample_;
            for (const auto& note : clip.notes)
            {
                if (note.startBeat >= endBeat)
                    break;
                if (note.pitchCount + note.pressureCount + note.slideCount == 0 || note.startBeat < clip.contentStartBeat)
                    continue;
                const double onSeconds = timeOf(note.startBeat);
                const double offSeconds = timeOf(std::min(note.endBeat, clipEndBeat));
                const double from = std::max(t0, onSeconds);
                const double to = std::min(t1, offSeconds);
                for (auto k = static_cast<long long>(std::floor(from / stepSeconds)) + 1; static_cast<double>(k) * stepSeconds < to; ++k)
                {
                    const double at = static_cast<double>(k) * stepSeconds;
                    if (at <= onSeconds)
                        continue;
                    const double beat = beatAt(at) - note.startBeat;
                    const double before = std::max(0.0, beatAt(at - stepSeconds) - note.startBeat);
                    const int offset = offsetOf(at);
                    if (note.pitchCount > 0)
                    {
                        const int value = bendValue(curveAt(clip, note.pitchFirst, note.pitchCount, beat));
                        if (value != bendValue(curveAt(clip, note.pitchFirst, note.pitchCount, before)))
                            slot.midi.addEvent(juce::MidiMessage::pitchWheel(note.channel, value), offset);
                    }
                    if (note.pressureCount > 0)
                    {
                        const int value = sevenBit(curveAt(clip, note.pressureFirst, note.pressureCount, beat));
                        if (value != sevenBit(curveAt(clip, note.pressureFirst, note.pressureCount, before)))
                        {
                            slot.midi.addEvent(juce::MidiMessage::channelPressureChange(note.channel, value), offset);
                            slot.midi.addEvent(juce::MidiMessage::aftertouchChange(note.channel, note.note, value), offset);
                        }
                    }
                    if (note.slideCount > 0)
                    {
                        const int value = sevenBit(curveAt(clip, note.slideFirst, note.slideCount, beat));
                        if (value != sevenBit(curveAt(clip, note.slideFirst, note.slideCount, before)))
                            slot.midi.addEvent(juce::MidiMessage::controllerEvent(note.channel, 74, value), offset);
                    }
                }
            }
        }

        for (const auto& control : clip.controls)
        {
            if (control.beat >= endBeat)
                break;
            if (control.beat < beginBeat || control.beat < clip.contentStartBeat)
                continue;

            const int offset = offsetOf(timeOf(control.beat));
            if (control.controller == 128)
                slot.midi.addEvent(juce::MidiMessage::pitchWheel(control.channel,
                                                                 juce::jlimit(0, 16383, juce::roundToInt(control.value * 16383.0f))),
                                   offset);
            else if (control.controller == 129)
                slot.midi.addEvent(juce::MidiMessage::channelPressureChange(control.channel, sevenBit(control.value)), offset);
            else
                slot.midi.addEvent(juce::MidiMessage::controllerEvent(control.channel, control.controller,
                                                                      juce::jlimit(0, 127, juce::roundToInt(control.value * 127.0f))),
                                   offset);
        }
    };

    for (const auto& clip : track.midiClips)
    {
        if (clip.startSeconds >= t1)
            break;
        if (clip.endSeconds <= t0)
            continue;

        if (clip.loopLength > 0.0 && clip.loopLength < clip.endSeconds - clip.startSeconds - 1.0e-9)
        {
            // Looped: every iteration replays the content of the first one, an iteration being the
            // same number of timeline beats (so loops keep their bars through tempo changes).
            const double startBeat = map.beatAt(clip.startSeconds);
            const double loopBeats = clip.loopBeats > 0.0 ? clip.loopBeats : clip.loopLength * map.bpmAt(clip.startSeconds) / 60.0;
            const auto first = static_cast<long long>(std::max(0.0, std::floor((map.beatAt(t0) - startBeat) / loopBeats)));
            const auto last =
                static_cast<long long>(std::floor((map.beatAt(std::min(t1, clip.endSeconds)) - startBeat) / loopBeats + 1.0e-9));
            for (auto k = first; k <= last; ++k)
            {
                const double iterationStart = map.secondsAt(startBeat + static_cast<double>(k) * loopBeats);
                const double iterationEnd = std::min(map.secondsAt(startBeat + static_cast<double>(k + 1) * loopBeats), clip.endSeconds);
                if (iterationEnd > t0 && iterationStart < t1 && iterationEnd > iterationStart)
                    schedule(clip, iterationStart, iterationEnd);
            }
            continue;
        }
        schedule(clip, clip.startSeconds, clip.endSeconds);
    }
}

void AudioEngine::renderAudioTrackSources(const RenderTrack& track, SlotState& slot) noexcept
{
    const int numSamples = currentNumSamples_;

    if (!(track.monitor == MonitorMode::automatic && track.armed))
    {
        // Not record-enabled with automatic monitoring: the clips, plus the input when monitoring is "IN".
        if (playing_)
            renderAudioClips(track, slot);
        if (track.monitor == MonitorMode::always)
            addInput(track, slot, 0, numSamples);
        return;
    }

    // Record-enabled. Input Only: always the input. Auto Input (tape style): the input while stopped
    // and while recording inside the punch window; the track's clips while playing otherwise.
    int from = 0;
    int to = numSamples;
    if (playing_ && !graph_->inputOnlyMonitoring)
    {
        const bool recording = capture_ != nullptr && (!capture_->inputs.empty() || capture_->captureMidi);
        if (!recording)
        {
            from = to = 0;
        }
        else
        {
            const auto sampleAt = [&](double seconds)
            {
                const double position = std::ceil((seconds - blockStartSeconds_) / secondsPerSample_ - 1.0e-9);
                return static_cast<int>(std::clamp(position, 0.0, static_cast<double>(numSamples)));
            };
            from = sampleAt(graph_->punchStart);
            to = std::max(from, sampleAt(graph_->punchEnd));
        }

        if (from > 0 || to < numSamples)
        {
            renderAudioClips(track, slot);
            if (to > from)
                for (int ch = 0; ch < track.layout.numChannels; ++ch)
                    slot.main.clear(ch, from, to - from);
        }
    }

    addInput(track, slot, from, to);
}

void AudioEngine::addInput(const RenderTrack& track, SlotState& slot, int from, int to) noexcept
{
    if (to <= from || track.inputChannel < 0 || track.inputChannel >= numInputs_)
        return;

    if (track.inputCount > 2)
    {
        // A multichannel track: one input per channel, consecutive from the first.
        for (int ch = 0; ch < std::min(track.inputCount, track.layout.numChannels); ++ch)
            if (track.inputChannel + ch < numInputs_)
                slot.main.addFrom(ch, from, inputBus_, track.inputChannel + ch, from, to - from);
        return;
    }

    const int second = track.inputStereo && track.inputChannel + 1 < numInputs_ ? track.inputChannel + 1 : track.inputChannel;
    slot.main.addFrom(0, from, inputBus_, track.inputChannel, from, to - from);
    slot.main.addFrom(1, from, inputBus_, second, from, to - from);
}

void AudioEngine::sumBusSources(const RenderTrack& track, SlotState& slot) noexcept
{
    const int numSamples = currentNumSamples_;

    const int numChannels = std::min(track.layout.numChannels, slot.main.getNumChannels());

    // Tracks routed here already deliver this bus's channels (their faders convert).
    for (const int source : track.busSources)
    {
        const auto& sourceSlot = slots_[static_cast<std::size_t>(graph_->tracks[static_cast<std::size_t>(source)].slot)];
        for (int ch = 0; ch < std::min(numChannels, sourceSlot.main.getNumChannels()); ++ch)
            slot.main.addFrom(ch, 0, sourceSlot.main, ch, 0, numSamples);
    }

    for (std::size_t sendIndex = 0; sendIndex < track.sends.size(); ++sendIndex)
    {
        const auto& send = track.sends[sendIndex];
        const auto& sourceTrack = graph_->tracks[static_cast<std::size_t>(send.sourceIndex)];
        const auto& sourceSlot = slots_[static_cast<std::size_t>(sourceTrack.slot)];
        double gain = send.gainAutomation.isEmpty() ? send.gain : automationToGain(send.gainAutomation.valueAt(automationTime(track.inputLatency)));
        if (sendIndex < static_cast<std::size_t>(kMaxModulatedSends))
            if (const double modulated = modulatedSends_[static_cast<std::size_t>(track.slot)][sendIndex]; !std::isnan(modulated))
                gain = modulated;

        if (send.auxNode != nullptr)
        {
            // A device send: two of the device's extra outputs (silent while its track is muted
            // or soloed away, as the track's own sends are).
            std::array<const Sample*, 2> outputs{send.auxNode->getAuxOutput(send.auxLeft), send.auxNode->getAuxOutput(send.auxRight)};
            if (!sourceTrack.audible || outputs[0] == nullptr || outputs[1] == nullptr)
                continue;
            if (send.delay > 0 && send.delayLine != nullptr)
            {
                delayInto(*send.delayLine, outputs.data(), 2, slot.inputScratch, numSamples);
                outputs = {slot.inputScratch.getReadPointer(0), slot.inputScratch.getReadPointer(1)};
            }
            for (int ch = 0; ch < 2; ++ch)
            {
                const Sample* source = outputs[static_cast<std::size_t>(ch)];
                if (!send.convert)
                {
                    if (ch < numChannels)
                        juce::FloatVectorOperations::addWithMultiply(slot.main.getWritePointer(ch), source, gain, numSamples);
                    continue;
                }
                for (int o = 0; o < std::min(send.matrix.numOutputs, numChannels); ++o)
                    if (const double g = send.matrix.gain[static_cast<std::size_t>(o)][static_cast<std::size_t>(ch)]; std::abs(g) > 1.0e-12)
                        juce::FloatVectorOperations::addWithMultiply(slot.main.getWritePointer(o), source, g * gain, numSamples);
            }
            continue;
        }

        const auto* tap = send.preFader ? &sourceSlot.pre : (sourceTrack.needsPostFaderCopy ? &sourceSlot.post : &sourceSlot.main);
        if (send.delay > 0 && send.delayLine != nullptr)
        {
            // Delay compensation: the send waits until the bus's other inputs arrive.
            delayInto(*send.delayLine, tap->getArrayOfReadPointers(), std::min(tap->getNumChannels(), slot.inputScratch.getNumChannels()),
                      slot.inputScratch, numSamples);
            tap = &slot.inputScratch;
        }
        const auto& buffer = *tap;
        if (send.convert)
        {
            // Into a bus of another layout: by speaker.
            for (int o = 0; o < std::min(send.matrix.numOutputs, numChannels); ++o)
                for (int i = 0; i < std::min(send.matrix.numInputs, buffer.getNumChannels()); ++i)
                    if (const double g = send.matrix.gain[static_cast<std::size_t>(o)][static_cast<std::size_t>(i)]; std::abs(g) > 1.0e-12)
                        slot.main.addFrom(o, 0, buffer, i, 0, numSamples, g * gain);
            continue;
        }
        for (int ch = 0; ch < std::min(numChannels, buffer.getNumChannels()); ++ch)
            slot.main.addFrom(ch, 0, buffer, ch, 0, numSamples, gain);
    }

    if (track.auxSourceIndex >= 0)
    {
        const auto& source = graph_->tracks[static_cast<std::size_t>(track.auxSourceIndex)];
        if (source.instrumentIndex >= 0 && source.instrumentIndex < static_cast<int>(source.devices.size()))
        {
            const auto* node = source.devices[static_cast<std::size_t>(source.instrumentIndex)].node;
            std::array<const Sample*, 2> outputs{node->getAuxOutput(track.auxChannel), node->getAuxOutput(track.auxChannel + 1)};
            if (track.auxDelay > 0 && track.auxDelayLine != nullptr && outputs[0] != nullptr && outputs[1] != nullptr)
            {
                // Delay compensation: the aux outputs wait for the bus's other inputs.
                delayInto(*track.auxDelayLine, outputs.data(), 2, slot.inputScratch, numSamples);
                outputs = {slot.inputScratch.getReadPointer(0), slot.inputScratch.getReadPointer(1)};
            }
            for (int ch = 0; ch < 2; ++ch)
            {
                const Sample* aux = outputs[static_cast<std::size_t>(ch)];
                if (aux == nullptr)
                    continue;
                if (!track.layout.isMultichannel())
                {
                    juce::FloatVectorOperations::add(slot.main.getWritePointer(ch), aux, numSamples);
                    continue;
                }
                for (int o = 0; o < std::min(track.auxMatrix.numOutputs, numChannels); ++o)
                    if (const double g = track.auxMatrix.gain[static_cast<std::size_t>(o)][static_cast<std::size_t>(ch)]; std::abs(g) > 1.0e-12)
                        juce::FloatVectorOperations::addWithMultiply(slot.main.getWritePointer(o), aux, g, numSamples);
            }
        }
    }
}

void AudioEngine::applyParameterAutomation(const std::vector<ParameterLane>& lanes) noexcept
{
    for (const auto& lane : lanes)
    {
        if (lane.parameter == nullptr || lane.curve.isEmpty())
            continue;

        const auto value = static_cast<float>(lane.curve.valueAt(automationTime(lane.latency)));
        if (std::abs(lane.parameter->getValue() - value) > 1.0e-6f)
            lane.parameter->setValue(value);
    }
}

void AudioEngine::clearModulation() noexcept
{
    constexpr double none = std::numeric_limits<double>::quiet_NaN();
    modulatedVolume_.fill(none);
    modulatedPan_.fill(none);
    for (auto& position : modulatedSpatial_)
        position.fill(none);
    for (auto& sends : modulatedSends_)
        sends.fill(none);
    modulatedMaster_ = none;
}

void AudioEngine::applyModulators(int numSamples) noexcept
{
    if (graph_ == nullptr || graph_->modulators.empty())
        return;
    constexpr double none = std::numeric_limits<double>::quiet_NaN();
    const double ppq = graph_->tempoMap->beatAt(positionSeconds_);
    const double bpm = graph_->tempoMap->bpmAtBeat(ppq);
    for (const auto& modulator : graph_->modulators)
    {
        if (modulator.source == nullptr)
            continue;
        // Bypassed: the targets go back to their own values (parameters stay where they are).
        const bool bypassed = modulator.node != nullptr && modulator.node->isBypassed();
        const double value =
            bypassed ? 0.0 : std::clamp(modulator.source->advanceModulation(numSamples, sampleRate_, bpm, ppq, playing_), 0.0, 1.0);
        for (const auto& target : modulator.targets)
        {
            const double mapped = std::clamp(target.minimum + (target.maximum - target.minimum) * value, 0.0, 1.0);
            const bool slotValid = target.slot >= 0 && target.slot < kMaxTracks;
            switch (target.kind)
            {
            case ModulationTarget::Kind::parameter:
                if (target.parameter != nullptr && !bypassed && std::abs(target.parameter->getValue() - static_cast<float>(mapped)) > 1.0e-6f)
                    target.parameter->setValue(static_cast<float>(mapped));
                break;
            case ModulationTarget::Kind::volume:
                if (slotValid)
                    modulatedVolume_[static_cast<std::size_t>(target.slot)] = bypassed ? none : automationToGain(mapped);
                break;
            case ModulationTarget::Kind::pan:
                if (slotValid)
                    modulatedPan_[static_cast<std::size_t>(target.slot)] = bypassed ? none : mapped * 2.0 - 1.0;
                break;
            case ModulationTarget::Kind::send:
                if (slotValid && target.sendIndex >= 0 && target.sendIndex < kMaxModulatedSends)
                    modulatedSends_[static_cast<std::size_t>(target.slot)][static_cast<std::size_t>(target.sendIndex)] =
                        bypassed ? none : automationToGain(mapped);
                break;
            case ModulationTarget::Kind::masterVolume: modulatedMaster_ = bypassed ? none : automationToGain(mapped); break;
            case ModulationTarget::Kind::azimuth:
            case ModulationTarget::Kind::elevation:
            case ModulationTarget::Kind::distance:
            case ModulationTarget::Kind::size:
                if (slotValid)
                {
                    const auto which = static_cast<std::size_t>(static_cast<int>(target.kind) - static_cast<int>(ModulationTarget::Kind::azimuth));
                    modulatedSpatial_[static_cast<std::size_t>(target.slot)][which] = bypassed ? none : mapped;
                }
                break;
            }
        }
    }
}

void AudioEngine::applyFader(const RenderTrack& track, SlotState& slot) noexcept
{
    const int numSamples = currentNumSamples_;

    double volume = track.volume;
    double pan = track.pan;
    const double faderTime = automationTime(track.faderLatency); // (the sound at the fader is that late)
    if (!track.volumeAutomation.isEmpty())
        volume = automationToGain(track.volumeAutomation.valueAt(faderTime));
    if (!track.panAutomation.isEmpty())
        pan = track.panAutomation.valueAt(faderTime) * 2.0 - 1.0;
    // A modulator (LFO) mapped to the fader or pan wins over automation.
    const auto slotIndex = static_cast<std::size_t>(track.slot);
    if (!std::isnan(modulatedVolume_[slotIndex]))
        volume = modulatedVolume_[slotIndex];
    if (!std::isnan(modulatedPan_[slotIndex]))
        pan = modulatedPan_[slotIndex];
    // The values the mixer shows while they move (NaN: the track's own settings).
    constexpr float none = std::numeric_limits<float>::quiet_NaN();
    const bool volumeMoves = !track.volumeAutomation.isEmpty() || !std::isnan(modulatedVolume_[slotIndex]);
    const bool panMoves = !track.panAutomation.isEmpty() || !std::isnan(modulatedPan_[slotIndex]);
    telemetry_.trackVolumes[slotIndex].store(volumeMoves ? static_cast<float>(volume) : none, std::memory_order_relaxed);
    telemetry_.trackPans[slotIndex].store(panMoves ? static_cast<float>(pan) : none, std::memory_order_relaxed);
    for (const auto& vca : track.vcaGains)
        volume *= vca.automation.isEmpty() ? vca.gain : automationToGain(vca.automation.valueAt(faderTime));

    if (track.isWide())
    {
        applyWideFader(track, slot, volume, pan, faderTime);
        return;
    }

    const auto [panLeft, panRight] = balancePanGains(pan);
    const double sign = track.phaseInverted ? -1.0 : 1.0;
    slot.gainLeft.setTargetValue(track.audible ? volume * panLeft * sign : 0.0);
    slot.gainRight.setTargetValue(track.audible ? volume * panRight * sign : 0.0);

    Sample* left = slot.main.getWritePointer(0);
    Sample* right = slot.main.getWritePointer(1);
    Sample peakLeft = 0.0;
    Sample peakRight = 0.0;

    for (int i = 0; i < numSamples; ++i)
    {
        left[i] *= slot.gainLeft.getNextValue();
        right[i] *= slot.gainRight.getNextValue();
        peakLeft = std::max(peakLeft, std::abs(left[i]));
        peakRight = std::max(peakRight, std::abs(right[i]));
    }

    const auto meterIndex = static_cast<std::size_t>(track.slot) * kMaxChannels;
    rt::atomicStoreMax(telemetry_.trackPeaks[meterIndex], static_cast<float>(peakLeft));
    rt::atomicStoreMax(telemetry_.trackPeaks[meterIndex + 1], static_cast<float>(peakRight));
    rt::atomicStoreMax(telemetry_.surfacePeaks[static_cast<std::size_t>(track.slot)], static_cast<float>(std::max(peakLeft, peakRight)));
}

std::array<double, 4> AudioEngine::spatialPosition(const RenderTrack& track, double faderTime) noexcept
{
    // Its own settings, its automation (normalised lanes), a modulator over both.
    std::array<double, 4> position{track.azimuth, track.elevation, track.distance, track.size};
    const std::array<const AutomationCurve*, 4> lanes{&track.azimuthAutomation, &track.elevationAutomation,
                                                      &track.distanceAutomation, &track.sizeAutomation};
    const auto& modulated = modulatedSpatial_[static_cast<std::size_t>(track.slot)];
    const auto fromNormalised = [](std::size_t which, double v)
    { return which == 0 ? v * 360.0 - 180.0 : (which == 1 ? v * 180.0 - 90.0 : v); };
    for (std::size_t k = 0; k < 4; ++k)
    {
        bool moves = false;
        if (!lanes[k]->isEmpty())
        {
            position[k] = fromNormalised(k, lanes[k]->valueAt(faderTime));
            moves = true;
        }
        if (!std::isnan(modulated[k]))
        {
            position[k] = fromNormalised(k, modulated[k]);
            moves = true;
        }
        telemetry_.trackSpatial[static_cast<std::size_t>(track.slot)][k].store(
            moves ? static_cast<float>(position[k]) : std::numeric_limits<float>::quiet_NaN(), std::memory_order_relaxed);
    }
    return position;
}

ChannelMatrix AudioEngine::spatialMatrix(const RenderTrack& track, double faderTime, int numIn, int numOut,
                                         std::array<double, kMaxChannels>& diffuse) noexcept
{
    const auto position = spatialPosition(track, faderTime);

    // Each input from its direction (a stereo track's sides 30 degrees either side), spread as its
    // size and distance say; its size's share of the power is played diffuse (decorrelated).
    const double size = std::clamp(position[3], 0.0, 1.0);
    const double spread = SpatialPanner::effectiveSpread(size, position[2]);
    const double direct = std::sqrt(1.0 - size);
    const bool stereo = numIn >= 2 && !track.mono;
    ChannelMatrix m;
    m.numInputs = numIn;
    m.numOutputs = numOut;
    diffuse.fill(0.0);
    for (int i = 0; i < numIn; ++i)
    {
        const double azimuth = position[0] + (stereo ? (i == 0 ? 30.0 : -30.0) : 0.0);
        const auto gains = track.spatialPanner->spreadGains(azimuth, position[1], spread);
        const double share = stereo ? 1.0 : 1.0 / numIn; // (a mono track's two channels are one signal)
        for (int o = 0; o < numOut; ++o)
        {
            const auto oi = static_cast<std::size_t>(o);
            m.gain[oi][static_cast<std::size_t>(i)] = gains[oi] * direct * share;
            diffuse[oi] += gains[oi] * gains[oi] / numIn; // (the inputs' average power)
        }
    }
    const double diffuseAmount = std::sqrt(size);
    for (int o = 0; o < numOut; ++o)
        diffuse[static_cast<std::size_t>(o)] = std::sqrt(diffuse[static_cast<std::size_t>(o)]) * diffuseAmount;
    return m;
}

void AudioEngine::applyWideFader(const RenderTrack& track, SlotState& slot, double volume, double pan, double faderTime) noexcept
{
    // Multichannel: the fader is a matrix from the track's channels to its destination's (surround
    // panner or conversion by speaker), with volume, phase and mute folded in. It ramps towards the
    // block's target like the stereo gains do.
    const int numSamples = currentNumSamples_;
    int numIn = std::min(track.layout.numChannels, slot.main.getNumChannels());
    int numOut = std::min(track.outputLayout.numChannels, slot.out.getNumChannels());

    std::array<double, kMaxChannels> diffuseTarget{};
    const bool spatial = track.pan3d && track.spatialPanner != nullptr && !track.object;
    ChannelMatrix target;
    if (track.object)
    {
        // An ADM object: its own channels (one for a mono track), not panned; where it is still
        // counts (for the metadata, and to show it moving).
        (void) spatialPosition(track, faderTime);
        numIn = numOut = track.mono ? 1 : std::min(2, numIn);
        target.numInputs = numIn;
        target.numOutputs = numOut;
        for (int c = 0; c < numOut; ++c)
            target.gain[static_cast<std::size_t>(c)][static_cast<std::size_t>(c)] = 1.0;
    }
    else
    {
        target = spatial ? spatialMatrix(track, faderTime, numIn, numOut, diffuseTarget)
                         : outputMatrix(track.layout, track.outputLayout, pan, track.panFrontRear, track.panCentre);
    }
    const double scale = track.audible ? volume * (track.phaseInverted ? -1.0 : 1.0) : 0.0;
    for (int o = 0; o < numOut; ++o)
    {
        for (int i = 0; i < numIn; ++i)
            target.gain[static_cast<std::size_t>(o)][static_cast<std::size_t>(i)] *= scale;
        diffuseTarget[static_cast<std::size_t>(o)] *= scale;
    }

    if (!slot.matrixValid || slot.matrix.numInputs != numIn || slot.matrix.numOutputs != numOut)
    {
        slot.matrix = ChannelMatrix{}; // (fade in from silence, like a fresh stereo track)
        slot.matrix.numInputs = numIn;
        slot.matrix.numOutputs = numOut;
        slot.matrixTarget = slot.matrix;
        slot.rampRemaining = 0;
        slot.matrixValid = true;
    }

    // A new target starts a fresh linear ramp from where the gains are now.
    bool changed = false;
    for (int o = 0; o < numOut && !changed; ++o)
        for (int i = 0; i < numIn && !changed; ++i)
            changed = std::abs(target.gain[static_cast<std::size_t>(o)][static_cast<std::size_t>(i)]
                               - slot.matrixTarget.gain[static_cast<std::size_t>(o)][static_cast<std::size_t>(i)]) > 1.0e-12;
    if (changed)
    {
        slot.matrixTarget = target;
        slot.rampRemaining = std::max(1, static_cast<int>(std::lround(kTrackGainRampSeconds * sampleRate_)));
    }

    ChannelMatrix end = slot.matrixTarget;
    if (slot.rampRemaining > numSamples)
    {
        const double fraction = static_cast<double>(numSamples) / slot.rampRemaining;
        for (int o = 0; o < numOut; ++o)
            for (int i = 0; i < numIn; ++i)
            {
                const auto oi = static_cast<std::size_t>(o);
                const auto ii = static_cast<std::size_t>(i);
                end.gain[oi][ii] = slot.matrix.gain[oi][ii] + (slot.matrixTarget.gain[oi][ii] - slot.matrix.gain[oi][ii]) * fraction;
            }
    }
    slot.rampRemaining = std::max(0, slot.rampRemaining - numSamples);

    for (int o = 0; o < numOut; ++o)
    {
        Sample* destination = slot.out.getWritePointer(o);
        std::fill_n(destination, numSamples, 0.0);
        for (int i = 0; i < numIn; ++i)
        {
            const double g0 = slot.matrix.gain[static_cast<std::size_t>(o)][static_cast<std::size_t>(i)];
            const double g1 = end.gain[static_cast<std::size_t>(o)][static_cast<std::size_t>(i)];
            const Sample* source = slot.main.getReadPointer(i);
            if (std::abs(g1 - g0) < 1.0e-12)
            {
                if (std::abs(g0) > 1.0e-12)
                    juce::FloatVectorOperations::addWithMultiply(destination, source, g0, numSamples);
                continue;
            }
            const double delta = (g1 - g0) / numSamples;
            for (int k = 0; k < numSamples; ++k)
                destination[k] += source[k] * (g0 + delta * (k + 1));
        }
    }
    slot.matrix = end;

    // The 3D panner's diffuse part: the track's signal (one mix of its inputs) through each output's
    // own decorrelation filter, its gain ramping across the block.
    const auto audible = [](double g) { return std::abs(g) > 1.0e-12; };
    const bool diffuseActive = std::any_of(diffuseTarget.begin(), diffuseTarget.begin() + numOut, audible)
                               || std::any_of(slot.diffuse.begin(), slot.diffuse.begin() + numOut, audible);
    if (spatial && diffuseActive && track.decorrelator != nullptr && slot.groupScratch.getNumChannels() >= 2
        && track.decorrelator->getNumChannels() >= numOut)
    {
        Sample* mix = slot.groupScratch.getWritePointer(0);
        Sample* filtered = slot.groupScratch.getWritePointer(1);
        const double inputGain = track.mono ? 1.0 / numIn : 1.0;
        std::fill_n(mix, numSamples, 0.0);
        for (int i = 0; i < numIn; ++i)
            juce::FloatVectorOperations::addWithMultiply(mix, slot.main.getReadPointer(i), inputGain, numSamples);
        for (int o = 0; o < numOut; ++o)
        {
            const auto oi = static_cast<std::size_t>(o);
            const double g0 = slot.diffuse[oi];
            const double g1 = diffuseTarget[oi];
            if (!audible(g0) && !audible(g1))
                continue;
            track.decorrelator->process(o, mix, filtered, numSamples);
            Sample* destination = slot.out.getWritePointer(o);
            const double delta = (g1 - g0) / numSamples;
            for (int k = 0; k < numSamples; ++k)
                destination[k] += filtered[k] * (g0 + delta * (k + 1));
        }
    }
    for (int o = 0; o < numOut; ++o)
        slot.diffuse[static_cast<std::size_t>(o)] = spatial ? diffuseTarget[static_cast<std::size_t>(o)] : 0.0;

    const auto meterIndex = static_cast<std::size_t>(track.slot) * kMaxChannels;
    for (int o = 0; o < numOut; ++o)
    {
        slot.main.copyFrom(o, 0, slot.out, o, 0, numSamples);
        const auto range = juce::FloatVectorOperations::findMinAndMax(slot.out.getReadPointer(o), numSamples);
        const double peak = std::max(std::abs(range.getStart()), std::abs(range.getEnd()));
        rt::atomicStoreMax(telemetry_.trackPeaks[meterIndex + static_cast<std::size_t>(o)], static_cast<float>(peak));
        rt::atomicStoreMax(telemetry_.surfacePeaks[static_cast<std::size_t>(track.slot)], static_cast<float>(peak));
    }
    for (int ch = numOut; ch < slot.main.getNumChannels(); ++ch)
        slot.main.clear(ch, 0, numSamples);
}

void AudioEngine::runChain(const std::vector<RenderDevice>& chain, juce::AudioBuffer<Sample>& buffer, int numChannels,
                           const ChannelGroups& groups, juce::MidiBuffer& midi, juce::AudioBuffer<Sample>* groupScratch) noexcept
{
    const int numSamples = currentNumSamples_;

    for (const auto& device : chain)
    {
        const juce::AudioBuffer<Sample>* sidechain = nullptr;
        if (device.sidechainSource >= 0)
        {
            const auto& source = graph_->tracks[static_cast<std::size_t>(device.sidechainSource)];
            sidechain = &slots_[static_cast<std::size_t>(source.slot)].main;
        }

        if (!device.loop.empty() && !device.node->isBypassed())
        {
            // An insert loop: the device up to its send, the loop's devices, then the rest of it.
            device.node->processSend(buffer, numSamples, midi);
            runChain(device.loop, buffer, 2, groups, midi, groupScratch);
            device.node->processReturn(buffer, numSamples, device.loopLatency);
            continue;
        }

        if (numChannels <= 2 || groups.count <= 1)
        {
            device.node->process(buffer, numSamples, midi, sidechain);
            continue;
        }

        // Linked instances: the companions follow the primary's parameters and bypass.
        const auto& parameters = device.node->getProcessor().getParameters();
        for (int g = 1; g < groups.count; ++g)
            if (auto* companion = device.companions[static_cast<std::size_t>(g - 1)])
            {
                companion->setBypassed(device.node->isBypassed());
                const auto& own = companion->getProcessor().getParameters();
                for (int p = 0; p < std::min(parameters.size(), own.size()); ++p)
                {
                    const float value = parameters.getUnchecked(p)->getValue();
                    if (std::abs(own.getUnchecked(p)->getValue() - value) > 1.0e-7f)
                        own.getUnchecked(p)->setValue(value);
                }
            }

        for (int g = 0; g < groups.count; ++g)
        {
            auto* node = g == 0 ? device.node : device.companions[static_cast<std::size_t>(g - 1)];
            const auto& group = groups.groups[static_cast<std::size_t>(g)];
            if (node == nullptr || group.first >= numChannels)
                continue; // (no instance: these channels pass through)

            if (group.second >= 0 && group.second < numChannels)
            {
                Sample* pair[2] = {buffer.getWritePointer(group.first), buffer.getWritePointer(group.second)};
                juce::AudioBuffer<Sample> view(pair, 2, numSamples);
                node->process(view, numSamples, midi, sidechain);
            }
            else if (groupScratch != nullptr && groupScratch->getNumChannels() >= 2)
            {
                // A single channel through a stereo device: dual mono in, the average out.
                groupScratch->copyFrom(0, 0, buffer, group.first, 0, numSamples);
                groupScratch->copyFrom(1, 0, buffer, group.first, 0, numSamples);
                Sample* pair[2] = {groupScratch->getWritePointer(0), groupScratch->getWritePointer(1)};
                juce::AudioBuffer<Sample> view(pair, 2, numSamples);
                node->process(view, numSamples, midi, sidechain);
                Sample* channel = buffer.getWritePointer(group.first);
                for (int i = 0; i < numSamples; ++i)
                    channel[i] = 0.5 * (pair[0][i] + pair[1][i]);
            }
        }
    }
}

void AudioEngine::foldDown(const juce::AudioBuffer<Sample>& source, int numChannels, const ChannelMatrix& matrix,
                           juce::AudioBuffer<Sample>& stereo, int numSamples) noexcept
{
    for (int o = 0; o < 2; ++o)
    {
        Sample* destination = stereo.getWritePointer(o);
        std::fill_n(destination, numSamples, 0.0);
        for (int i = 0; i < std::min(numChannels, matrix.numInputs); ++i)
            if (const double g = matrix.gain[static_cast<std::size_t>(o)][static_cast<std::size_t>(i)]; std::abs(g) > 1.0e-12)
                juce::FloatVectorOperations::addWithMultiply(destination, source.getReadPointer(i), g, numSamples);
    }
}

int AudioEngine::masterChannels() const noexcept
{
    return graph_ != nullptr ? std::min(graph_->masterLayout.numChannels, masterBus_.getNumChannels()) : 2;
}

void AudioEngine::applyPostFader(const RenderTrack& track, SlotState& slot) noexcept
{
    const int numSamples = currentNumSamples_;
    const double volume = track.postVolumeAutomation.isEmpty() ? track.postVolume
                                                               : automationToGain(track.postVolumeAutomation.valueAt(automationTime(track.faderLatency)));
    slot.postGain.setTargetValue(track.postAudible ? volume : 0.0);
    const int numChannels = std::min(track.outputLayout.numChannels, slot.main.getNumChannels());
    auto* const* channels = slot.main.getArrayOfWritePointers();
    for (int i = 0; i < numSamples; ++i)
    {
        const Sample gain = slot.postGain.getNextValue();
        for (int ch = 0; ch < numChannels; ++ch)
            channels[ch][i] *= gain;
    }

    // Post-fader devices (like the inserts of a master fader).
    runChain(track.postDevices, slot.main, numChannels, track.outputGroups, slot.midi, &slot.groupScratch);
}

void AudioEngine::applyMasterFader(int numSamples) noexcept
{
    const double volume = graph_->masterFaderAutomation.isEmpty() ? graph_->masterFaderVolume
                                                                  : automationToGain(graph_->masterFaderAutomation.valueAt(automationTime(graph_->masterVolumeLatency)));
    masterFaderGain_.setTargetValue(graph_->masterFaderAudible ? volume : 0.0);
    const int numMaster = masterChannels();
    auto* const* channels = masterBus_.getArrayOfWritePointers();
    for (int i = 0; i < numSamples; ++i)
    {
        const Sample gain = masterFaderGain_.getNextValue();
        for (int ch = 0; ch < numMaster; ++ch)
            channels[ch][i] *= gain;
    }

    applyParameterAutomation(graph_->masterFaderParameterLanes);
    masterMidi_.clear();
    runChain(graph_->masterFaderDevices, masterBus_, numMaster, graph_->masterGroups, masterMidi_, &masterScratch_);
}

double AudioEngine::automationTime(int latencySamples) const noexcept
{
    if (latencySamples <= 0)
        return blockStartSeconds_;
    double seconds = blockStartSeconds_ - latencySamples * secondsPerSample_;
    // In a loop, what is heard just after the loop start was played just before its end.
    if (playing_ && loopEnabled_ && !ignoreLoop_ && loopEnd_ > loopStart_ && blockStartSeconds_ >= loopStart_ && seconds < loopStart_)
        seconds += loopEnd_ - loopStart_;
    return seconds;
}

void AudioEngine::delayInto(InputDelayLine& line, const Sample* const* inputs, int numChannels, juce::AudioBuffer<Sample>& output,
                            int numSamples) noexcept
{
    const int length = line.length;
    const int start = line.position;
    const int channels = std::min(numChannels, output.getNumChannels());
    for (int ch = 0; ch < channels; ++ch)
    {
        Sample* out = output.getWritePointer(ch);
        if (static_cast<std::size_t>(ch) >= line.rings.size() || inputs[ch] == nullptr)
        {
            juce::FloatVectorOperations::clear(out, numSamples);
            continue;
        }
        Sample* ring = line.rings[static_cast<std::size_t>(ch)].data();
        const Sample* in = inputs[ch];
        int position = start;
        for (int i = 0; i < numSamples; ++i)
        {
            out[i] = ring[position];
            ring[position] = in[i];
            if (++position == length)
                position = 0;
        }
    }
    line.position = (start + numSamples) % length;
}

void AudioEngine::applyCompensationDelay(const RenderTrack& track, SlotState& slot) noexcept
{
    const int capacity = slot.delay.getNumSamples();
    const int delay = std::clamp(track.compensationDelay, 0, std::max(0, capacity - 1));

    if (delay != slot.currentDelay)
    {
        slot.delay.clear();
        slot.delayWrite = 0;
        slot.currentDelay = delay;
    }

    if (delay == 0)
        return;

    const int numSamples = currentNumSamples_;

    for (int ch = 0; ch < std::min(track.outputLayout.numChannels, slot.delay.getNumChannels()); ++ch)
    {
        Sample* signal = slot.main.getWritePointer(ch);
        Sample* ring = slot.delay.getWritePointer(ch);
        int write = slot.delayWrite;

        for (int i = 0; i < numSamples; ++i)
        {
            ring[write] = signal[i];
            signal[i] = ring[(write - delay + capacity) % capacity];
            write = (write + 1) % capacity;
        }
    }

    slot.delayWrite = (slot.delayWrite + numSamples) % capacity;
}

//==================================================================================================
// Master

void AudioEngine::renderMaster(int numSamples) noexcept
{
    // Tracks routed to the master deliver its channels (their faders convert).
    const int numMaster = masterChannels();
    for (const int source : graph_->masterSources)
    {
        const auto& sourceSlot = slots_[static_cast<std::size_t>(graph_->tracks[static_cast<std::size_t>(source)].slot)];
        for (int ch = 0; ch < std::min(numMaster, sourceSlot.main.getNumChannels()); ++ch)
            masterBus_.addFrom(ch, 0, sourceSlot.main, ch, 0, numSamples);
    }
    sumMasterToMono(numSamples); // (a mono master's devices get the mono mix, on both sides)

    applyParameterAutomation(graph_->masterParameterLanes);
    masterMidi_.clear();
    runChain(graph_->masterDevices, masterBus_, numMaster, graph_->masterGroups, masterMidi_, &masterScratch_);
}

void AudioEngine::sumMasterToMono(int numSamples) noexcept
{
    if (graph_ == nullptr || !graph_->masterMono || masterBus_.getNumChannels() < 2)
        return;
    Sample* left = masterBus_.getWritePointer(0);
    Sample* right = masterBus_.getWritePointer(1);
    for (int i = 0; i < numSamples; ++i)
        left[i] = right[i] = 0.5 * (left[i] + right[i]);
}

void AudioEngine::captureInputs(int /*inputOffset*/, int numSamples) noexcept
{
    for (const auto& target : capture_->inputs)
    {
        if (target.stream == nullptr || target.firstChannel >= numInputs_)
            continue;

        std::array<const Sample*, kMaxChannels> channels{};
        const int count = std::clamp(target.numChannels, 1, kMaxChannels);
        for (int ch = 0; ch < count; ++ch)
            channels[static_cast<std::size_t>(ch)] = inputBus_.getReadPointer(std::min(target.firstChannel + ch, numInputs_ - 1));
        target.stream->write(channels.data(), count, numSamples);
    }
}

void AudioEngine::writeOutputsAndMeter(float* const* outputs, int numOutputs, int offset, int numSamples) noexcept
{
    const int numMaster = masterChannels();
    std::array<Sample, kMaxChannels> peaks{};
    std::uint64_t clipped = 0;

    for (int ch = 0; ch < numMaster; ++ch)
    {
        const Sample* channel = masterBus_.getReadPointer(ch);
        Sample peak = 0.0;
        for (int i = 0; i < numSamples; ++i)
        {
            const Sample v = std::abs(channel[i]);
            peak = std::max(peak, v);
            clipped += v > 1.0 ? 1u : 0u;
        }
        peaks[static_cast<std::size_t>(ch)] = peak;
    }

    const auto silence = [&](int ch)
    {
        if (outputs[ch] != nullptr)
            std::fill_n(outputs[ch] + offset, numSamples, 0.0f);
    };

    // A surround master: as Preferences > Surround says. An offline render (an export) is not
    // monitoring: every channel to its own output, or the ITU fold-down into fewer.
    auto rendering = SurroundRendering::stereo;
    if (numMaster > 2 && offlineActive_.load(std::memory_order_acquire))
    {
        rendering = numOutputs >= numMaster ? SurroundRendering::discrete : SurroundRendering::foldDown;
    }
    else if (graph_ != nullptr && graph_->objectOutputs)
    {
        rendering = SurroundRendering::renderer; // (an external renderer does the monitoring)
    }
    else if (numMaster > 2)
    {
        switch (surround_.mode)
        {
        case command::SurroundMonitoring::standard:
            rendering = numOutputs >= numMaster ? SurroundRendering::discrete : SurroundRendering::frontPair;
            break;
        case command::SurroundMonitoring::foldDown:
            rendering = numOutputs >= numMaster ? SurroundRendering::discrete : SurroundRendering::foldDown;
            break;
        case command::SurroundMonitoring::virtualizer:
            rendering = SurroundRendering::virtualizer;
            break;
        case command::SurroundMonitoring::device:
            // (a stereo device has no virtualizer to hand the channels to: ours instead)
            rendering = numOutputs >= 4 ? SurroundRendering::device : SurroundRendering::virtualizer;
            break;
        }
    }
    telemetry_.surroundRendering.store(static_cast<int>(rendering), std::memory_order_relaxed);

    if (rendering == SurroundRendering::renderer)
        writeRendererOutputs(outputs, numOutputs, offset, numSamples);
    else if (rendering == SurroundRendering::virtualizer)
        writeVirtualized(outputs, numOutputs, offset, numSamples);
    else if (rendering == SurroundRendering::device)
        writeToDevice(outputs, numOutputs, offset, numSamples);
    else if (rendering == SurroundRendering::frontPair)
        writeFrontPair(outputs, numOutputs, offset, numSamples);
    else if (numOutputs >= numMaster)
    {
        // Every master channel has its own output, in the master's channel order.
        for (int ch = 0; ch < numOutputs; ++ch)
        {
            if (outputs[ch] == nullptr)
                continue;
            if (ch >= numMaster)
            {
                silence(ch);
                continue;
            }
            const Sample* source = masterBus_.getReadPointer(ch);
            for (int i = 0; i < numSamples; ++i)
                outputs[ch][offset + i] = static_cast<IoSample>(source[i]);
        }
    }
    else
    {
        // Fewer outputs than master channels: a stereo fold-down (and its mono sum on one output).
        const bool stereoMaster = numMaster <= 2;
        const auto& fold = graph_ != nullptr ? graph_->masterFoldDown : ChannelMatrix{};
        for (int ch = 0; ch < numOutputs; ++ch)
        {
            if (outputs[ch] == nullptr)
                continue;
            if (ch >= 2)
            {
                silence(ch);
                continue;
            }
            float* destination = outputs[ch] + offset;
            for (int i = 0; i < numSamples; ++i)
            {
                double left = 0.0;
                double right = 0.0;
                if (stereoMaster)
                {
                    left = masterBus_.getSample(0, i);
                    right = masterBus_.getSample(std::min(1, numMaster - 1), i);
                }
                else
                {
                    for (int m = 0; m < std::min(numMaster, fold.numInputs); ++m)
                    {
                        const Sample v = masterBus_.getSample(m, i);
                        left += fold.gain[0][static_cast<std::size_t>(m)] * v;
                        right += fold.gain[1][static_cast<std::size_t>(m)] * v;
                    }
                }
                destination[i] = static_cast<IoSample>(numOutputs == 1 ? 0.5 * (left + right) : (ch == 0 ? left : right));
            }
        }
    }

    rt::atomicStoreMax(telemetry_.masterPeakLeft, static_cast<float>(peaks[0]));
    rt::atomicStoreMax(telemetry_.masterPeakRight, static_cast<float>(numChannels_ == 1 || numMaster < 2 ? peaks[0] : peaks[1]));
    for (int ch = 0; ch < numMaster; ++ch)
        rt::atomicStoreMax(telemetry_.masterPeaks[static_cast<std::size_t>(ch)], static_cast<float>(peaks[static_cast<std::size_t>(ch)]));
    // (A mono master meters its one channel.)
    telemetry_.masterChannels.store(graph_ != nullptr && graph_->masterMono ? 1 : numMaster, std::memory_order_relaxed);

    if (clipped > 0)
        telemetry_.clippedSamples.fetch_add(clipped, std::memory_order_relaxed);
}

void AudioEngine::writeRendererOutputs(float* const* outputs, int numOutputs, int offset, int numSamples) noexcept
{
    // The bed as it is, one output per channel, then each object's channels (as many as fit).
    int next = 0;
    const auto put = [&](const Sample* source)
    {
        if (next < numOutputs && outputs[next] != nullptr)
            for (int i = 0; i < numSamples; ++i)
                outputs[next][offset + i] = static_cast<IoSample>(source[i]);
        ++next;
    };
    for (int ch = 0; ch < masterChannels(); ++ch)
        put(masterBus_.getReadPointer(ch));
    for (const auto& object : graph_->objects)
    {
        const auto& slot = slots_[static_cast<std::size_t>(object.slot)];
        for (int ch = 0; ch < object.numChannels && ch < slot.main.getNumChannels(); ++ch)
            put(slot.main.getReadPointer(ch));
    }
    for (int ch = next; ch < numOutputs; ++ch)
        if (outputs[ch] != nullptr)
            std::fill_n(outputs[ch] + offset, numSamples, 0.0f);
}

void AudioEngine::writeVirtualized(float* const* outputs, int numOutputs, int offset, int numSamples) noexcept
{
    const int numMaster = masterChannels();
    const auto& layout = graph_->masterLayout;
    const auto output = surround_.speakers ? dsp::SurroundVirtualizer::Output::speakers : dsp::SurroundVirtualizer::Output::headphones;
    if (virtualizerDirty_ || virtualizer_.getLayout() != layout)
    {
        virtualizer_.configure(layout, output, static_cast<double>(surround_.room));
        virtualizerDirty_ = false;
    }

    std::array<const Sample*, kMaxChannels> in{};
    for (int ch = 0; ch < numMaster; ++ch)
        in[static_cast<std::size_t>(ch)] = masterBus_.getReadPointer(ch);
    auto* left = virtualizerScratch_.getWritePointer(0);
    auto* right = virtualizerScratch_.getWritePointer(1);
    virtualizer_.process(in.data(), numMaster, left, right, numSamples);

    for (int ch = 0; ch < numOutputs; ++ch)
    {
        if (outputs[ch] == nullptr)
            continue;
        float* destination = outputs[ch] + offset;
        if (ch >= 2)
            std::fill_n(destination, numSamples, 0.0f);
        else
            for (int i = 0; i < numSamples; ++i)
                destination[i] = static_cast<IoSample>(numOutputs == 1 ? 0.5 * (left[i] + right[i]) : (ch == 0 ? left[i] : right[i]));
    }
}

void AudioEngine::writeToDevice(float* const* outputs, int numOutputs, int offset, int numSamples) noexcept
{
    // The device's speakers in its own channel order; the master's are converted to them by speaker.
    const int numMaster = masterChannels();
    const auto& layout = graph_->masterLayout;
    const auto device = dsp::deviceLayout(numOutputs, surround_.alsaOrder);
    if (deviceMatrixOutputs_ != numOutputs || deviceMatrixAlsa_ != surround_.alsaOrder || deviceMatrixFrom_ != layout)
    {
        deviceMatrix_ = conversionMatrix(layout, device);
        deviceMatrixFrom_ = layout;
        deviceMatrixOutputs_ = numOutputs;
        deviceMatrixAlsa_ = surround_.alsaOrder;
    }

    for (int o = 0; o < numOutputs; ++o)
    {
        if (outputs[o] == nullptr)
            continue;
        float* destination = outputs[o] + offset;
        if (o >= device.numChannels)
        {
            std::fill_n(destination, numSamples, 0.0f);
            continue;
        }
        const auto& row = deviceMatrix_.gain[static_cast<std::size_t>(o)];
        for (int i = 0; i < numSamples; ++i)
        {
            double sum = 0.0;
            for (int m = 0; m < std::min(numMaster, deviceMatrix_.numInputs); ++m)
                sum += row[static_cast<std::size_t>(m)] * masterBus_.getSample(m, i);
            destination[i] = static_cast<IoSample>(sum);
        }
    }
}

void AudioEngine::writeFrontPair(float* const* outputs, int numOutputs, int offset, int numSamples) noexcept
{
    // Standard: nothing is mixed - the front left and right speakers, as they are.
    const auto& layout = graph_->masterLayout;
    const int leftIndex = std::max(0, layout.indexOf(Speaker::left));
    const int rightIndex = layout.indexOf(Speaker::right) >= 0 ? layout.indexOf(Speaker::right) : std::min(1, masterChannels() - 1);
    const Sample* left = masterBus_.getReadPointer(leftIndex);
    const Sample* right = masterBus_.getReadPointer(rightIndex);
    for (int ch = 0; ch < numOutputs; ++ch)
    {
        if (outputs[ch] == nullptr)
            continue;
        float* destination = outputs[ch] + offset;
        if (ch >= 2)
            std::fill_n(destination, numSamples, 0.0f);
        else
            for (int i = 0; i < numSamples; ++i)
                destination[i] = static_cast<IoSample>(numOutputs == 1 ? 0.5 * (left[i] + right[i]) : (ch == 0 ? left[i] : right[i]));
    }
}

void AudioEngine::publishLoad(Clock::duration elapsed, int numSamples) noexcept
{
    const double periodSeconds = static_cast<double>(numSamples) / sampleRate_;
    const double elapsedSeconds = std::chrono::duration<double>(elapsed).count();
    const double instantaneousLoad = elapsedSeconds / periodSeconds;

    smoothedLoad_ += kLoadSmoothingCoefficient * (instantaneousLoad - smoothedLoad_);

    telemetry_.dspLoad.store(static_cast<float>(smoothedLoad_), std::memory_order_relaxed);
    rt::atomicStoreMax(telemetry_.dspLoadPeak, static_cast<float>(instantaneousLoad));
}

void AudioEngine::updatePlayHead() noexcept
{
    // The tempo map at the block's start: its tempo (within a ramp, the tempo there), signature
    // and bar.
    static const time::TempoMap fallback;
    const auto& map = graph_ != nullptr && graph_->tempoMap != nullptr ? *graph_->tempoMap : fallback;
    const double ppq = map.beatAt(positionSeconds_);
    const auto signature = map.signatureAt(ppq);

    juce::AudioPlayHead::PositionInfo info;
    info.setBpm(map.bpmAtBeat(ppq));
    info.setTimeSignature(juce::AudioPlayHead::TimeSignature{signature.numerator, signature.denominator});
    info.setTimeInSeconds(positionSeconds_);
    info.setTimeInSamples(static_cast<juce::int64>(std::llround(positionSeconds_ * sampleRate_)));
    info.setPpqPosition(ppq);
    info.setPpqPositionOfLastBarStart(map.beatOfBar(map.barAt(ppq)));
    info.setBarCount(map.barAt(ppq));
    info.setIsPlaying(playing_);
    info.setIsRecording(capture_ != nullptr && (!capture_->inputs.empty() || capture_->captureMidi));
    info.setIsLooping(loopEnabled_);
    info.setLoopPoints(juce::AudioPlayHead::LoopPoints{map.beatAt(loopStart_), map.beatAt(loopEnd_)});
    playHead_.info = info;
}

} // namespace dojo::engine
