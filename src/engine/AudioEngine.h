#pragma once

#include "core/Types.h"
#include "core/rt/SpscQueue.h"
#include "core/rt/ThreadOwnershipChecker.h"
#include "engine/EngineCommands.h"
#include "engine/EngineTelemetry.h"
#include "engine/TrackTaps.h"
#include "engine/Preview.h"
#include "engine/RealtimeHandoff.h"
#include "engine/RenderGraph.h"
#include "engine/WorkerPool.h"
#include "engine/dsp/SurroundVirtualizer.h"
#include "engine/dsp/TestToneGenerator.h"

#include <juce_audio_basics/juce_audio_basics.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <limits>
#include <vector>

namespace dojo::engine
{

struct CaptureSession;

/**
    The real-time heart of The Dojo.

    AudioEngine owns all state touched by the audio thread and is deliberately independent of how
    it is driven: the device host calls process() from the driver's callback, the test-suite calls
    it directly, and the exporter calls renderOffline() from its own thread while live processing is
    paused.

    Threading contract
    ------------------
    | Function                     | Thread                                      | Real-time safe |
    |------------------------------|---------------------------------------------|----------------|
    | prepare / release            | any non-RT thread, never while rendering    | no (allocates) |
    | post / collect* / release*   | the message thread                          | yes            |
    | process                      | the audio thread (+ its worker pool)        | YES            |
    | begin/endOfflineRender       | the export thread                           | no             |
    | renderOffline                | the export thread, between begin/end        | yes            |

    Nothing reachable from process() allocates or frees memory, takes a lock, blocks or calls into the
    UI. Debug builds verify the allocation rule on the audio thread *and* the worker threads
    (dojo::rt::ScopedRealtimeSection + the allocation trap) and the test-suite asserts it.

    Signal path (per block)
    -----------------------
        for each dependency level of the RenderGraph, in parallel across the WorkerPool:
            track source (clips / MIDI clips -> instrument / bus sum of children, sends, aux outs /
                          monitored input)
            -> device chain (sidechains pulled from earlier levels)
            -> pre-fader copy (for pre-fader sends) -> smoothed volume/pan (automation) -> meter
            -> latency-compensation delay
        master: sum of tracks routed to master -> master devices -> master gain -> meter -> device out
*/
class AudioEngine final
{
public:
    static constexpr std::size_t kCommandQueueCapacity = 4096;

    explicit AudioEngine(int numWorkerThreads = WorkerPool::defaultWorkerCount());
    ~AudioEngine();

    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    //==============================================================================================
    // Lifecycle — non-real-time; never while rendering.

    /** Allocates every buffer the audio thread will need for blocks of up to `maximumBlockSize`,
        then calls onPrepare (to prepare every processor at the same rate/size). */
    void prepare(double sampleRate, int maximumBlockSize, int numOutputChannels, int numInputChannels = 0);

    /** The audio device's own input and output latency (samples, as its driver reports them; 0 if
        unknown), which HW Inserts take as their round trip until they have measured it. */
    void setDeviceLatency(int inputSamples, int outputSamples) noexcept
    {
        deviceLatency_.store(std::max(0, inputSamples) + std::max(0, outputSamples), std::memory_order_relaxed);
    }

    /** Marks the engine unprepared; process() outputs silence until the next prepare(). */
    void release() noexcept;

    /** Called at the end of prepare() with (sampleRate, maximumBlockSize) — used to prepare devices. */
    std::function<void(double, int)> onPrepare;

    [[nodiscard]] bool isPrepared() const noexcept { return prepared_.load(std::memory_order_acquire); }
    [[nodiscard]] double getSampleRate() const noexcept
    {
        return publishedSampleRate_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] int getMaximumBlockSize() const noexcept
    {
        return publishedBlockSize_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] int getNumInputChannels() const noexcept { return numInputs_; }

    /** The play head the engine exposes to devices and plug-ins (tempo, position, loop). */
    [[nodiscard]] juce::AudioPlayHead* getPlayHead() noexcept { return &playHead_; }
    /** Taps of watched tracks' post-fader sound, for spectrum displays (UI-safe, lock-free). */
    [[nodiscard]] TrackTaps& getTrackTaps() noexcept { return taps_; }

    //==============================================================================================
    // Message thread

    [[nodiscard]] bool post(const EngineCommand& command) noexcept;
    [[nodiscard]] TelemetrySnapshot collectTelemetry() noexcept;
    [[nodiscard]] StereoPeak collectTrackPeak(int slot) noexcept;
    /** Every channel's peak of a slot (multichannel meters); also resets channels 0 and 1. */
    [[nodiscard]] ChannelPeaks collectTrackPeaks(int slot) noexcept;
    [[nodiscard]] float collectInputPeak(int channel) noexcept;
    /** A track's peak (all channels) since control surfaces last asked (their meters' own reading). */
    [[nodiscard]] float collectSurfacePeak(int slot) noexcept;
    /** A slot's room as the engine last set it (any thread): its channels and delay ring length. */
    struct SlotCapacity
    {
        int channels = 2;
        int delaySamples = kMaxCompensationSamples;
    };
    [[nodiscard]] SlotCapacity getSlotCapacity(int slot) const noexcept;
    /** A track's fader gain (linear) and pan (-1..1) while a modulator or automation moves them;
        NaN when they are the track's own settings. */
    [[nodiscard]] float getMovingVolume(int slot) const noexcept
    {
        return slot >= 0 && slot < kMaxTracks ? telemetry_.trackVolumes[static_cast<std::size_t>(slot)].load(std::memory_order_relaxed)
                                              : std::numeric_limits<float>::quiet_NaN();
    }
    [[nodiscard]] float getMovingPan(int slot) const noexcept
    {
        return slot >= 0 && slot < kMaxTracks ? telemetry_.trackPans[static_cast<std::size_t>(slot)].load(std::memory_order_relaxed)
                                              : std::numeric_limits<float>::quiet_NaN();
    }
    [[nodiscard]] float getMovingMasterVolume() const noexcept { return telemetry_.masterVolume.load(std::memory_order_relaxed); }
    /** The 3D panner's position while automation or a modulator moves it: azimuth, elevation
        (degrees), distance, size (`which` 0..3); NaN when it is the track's own. */
    [[nodiscard]] float getMovingSpatial(int slot, int which) const noexcept
    {
        return slot >= 0 && slot < kMaxTracks && which >= 0 && which < 4
                   ? telemetry_.trackSpatial[static_cast<std::size_t>(slot)][static_cast<std::size_t>(which)].load(std::memory_order_relaxed)
                   : std::numeric_limits<float>::quiet_NaN();
    }

    [[nodiscard]] std::uint64_t getAppliedGraphSerial() const noexcept
    {
        return telemetry_.appliedGraphSerial.load(std::memory_order_acquire);
    }

    void releaseRetiredGraphs() noexcept;

    [[nodiscard]] LiveMidiQueue& getLiveMidiQueue() noexcept { return liveMidi_; }
    /** File previews (browser): added to the device output after the mix, live callbacks only. */
    [[nodiscard]] PreviewPlayer& getPreviewPlayer() noexcept { return preview_; }

    /** Monotonic count of finished processing cycles (live or offline). For deferred releases. */
    [[nodiscard]] std::uint64_t getProcessEpoch() const noexcept { return epoch_.load(std::memory_order_acquire); }

    /** False while nothing can be rendering: no device running and no offline render. */
    [[nodiscard]] bool isProcessingActive() const noexcept
    {
        return isPrepared() || offlineActive_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool isCaptureActive() const noexcept
    {
        return telemetry_.captureActive.load(std::memory_order_acquire);
    }
    [[nodiscard]] double getCaptureStartSeconds() const noexcept { return telemetry_.captureStartSeconds.load(); }
    /** Number of StopCapture commands the audio thread has handled (acknowledgement for the owner of
        a CaptureSession: once this passes the value read before posting StopCapture, the session is
        no longer referenced). */
    [[nodiscard]] std::uint32_t getCaptureStopCount() const noexcept
    {
        return telemetry_.captureStops.load(std::memory_order_acquire);
    }

    //==============================================================================================
    // Offline rendering (export thread)

    /** Pauses live processing (the device then outputs silence) and makes the calling thread the
        renderer. Waits for a live callback that is in progress to finish; returns false (and does
        not pause) if it does not finish within `timeoutMs`. */
    bool beginOfflineRender(int timeoutMs = 2000);

    /** Renders the next block exactly like the live callback would. Real-time safe. */
    void renderOffline(float* const* outputs, int numOutputs, int numSamples) noexcept;

    void endOfflineRender();

    /** While rendering offline: sets the transport directly (the offline renderer owns it). With
        `ignoreLoop`, the loop range is ignored until the next call. */
    void setOfflineTransport(double positionSeconds, bool playing, bool ignoreLoop) noexcept;

    /** While rendering offline: applies posted commands now (e.g. to stop the transport before
        handing back to the live callback). Call from the thread that owns the offline render. */
    void applyCommandsOffline() noexcept;

    /** While rendering offline: a track slot's output (post-fader, latency-compensated) of the last
        rendered block, for stem exports. */
    [[nodiscard]] const juce::AudioBuffer<Sample>& getSlotOutput(int slot) const noexcept
    {
        return slots_[static_cast<std::size_t>(std::clamp(slot, 0, kMaxTracks - 1))].main;
    }

    //==============================================================================================
    // Audio thread

    void process(const float* const* inputs, int numInputs, float* const* outputs, int numOutputs,
                 int numSamples) noexcept;

private:
    using Clock = std::chrono::steady_clock;

    struct SlotState
    {
        std::uint32_t trackId = 0;
        juce::SmoothedValue<Sample, juce::ValueSmoothingTypes::Linear> gainLeft;
        juce::SmoothedValue<Sample, juce::ValueSmoothingTypes::Linear> gainRight;
        juce::SmoothedValue<Sample, juce::ValueSmoothingTypes::Linear> postGain; ///< a Master Fader on this bus
        juce::AudioBuffer<Sample> main; ///< working buffer; holds the post-fader output after processing
        juce::AudioBuffer<Sample> pre;  ///< pre-fader copy (when a pre-fader send needs it)
        juce::AudioBuffer<Sample> post; ///< post-fader copy before the compensation delay (post-fader sends)
        juce::AudioBuffer<Sample> inputScratch; ///< a bus: one incoming send or aux output, delayed
        juce::MidiBuffer midi;
        juce::AudioBuffer<Sample> delay; ///< latency-compensation ring
        int delayWrite = 0;
        int currentDelay = 0;
        bool panic = false; ///< send all-notes-off before the next block

        // Wide slots only (multichannel signals):
        juce::AudioBuffer<Sample> out;          ///< the fader's output while it converts layouts
        juce::AudioBuffer<Sample> groupScratch; ///< a mono channel group as dual mono for a stereo device
        ChannelMatrix matrix;                   ///< the fader's current (smoothed) matrix
        ChannelMatrix matrixTarget;             ///< ... the one it ramps to
        int rampRemaining = 0;                  ///< samples left in that (linear) ramp
        bool matrixValid = false;
        std::array<double, kMaxChannels> diffuse{}; ///< the 3D panner's diffuse gains (ramped per block)
    };

    class PlayHead final : public juce::AudioPlayHead
    {
    public:
        juce::Optional<PositionInfo> getPosition() const override { return info; }
        PositionInfo info;
    };

    void renderBlock(const float* const* inputs, int numInputs, float* const* outputs, int numOutputs,
                     int numSamples) noexcept;
    void renderSubBlock(int inputOffset, float* const* outputs, int numOutputs, int offset,
                        int numSamples) noexcept;

    void applyPendingCommands() noexcept;
    void handle(const command::SetPlaying& cmd) noexcept;
    void handle(const command::Locate& cmd) noexcept;
    void handle(const command::SetMasterGain& cmd) noexcept;
    void handle(const command::SetTestTone& cmd) noexcept;
    void handle(const command::SetLoop& cmd) noexcept;
    void handle(const command::SetSpeed& cmd) noexcept;
    void handle(const command::SetStopAtEnd& cmd) noexcept;
    void handle(const command::SetSurroundMonitoring& cmd) noexcept;
    /** The master on fewer (or other) outputs than its channels: the virtualizer, the device's own
        surround channels or the front pair. */
    void writeVirtualized(float* const* outputs, int numOutputs, int offset, int numSamples) noexcept;
    void writeToDevice(float* const* outputs, int numOutputs, int offset, int numSamples) noexcept;
    void writeFrontPair(float* const* outputs, int numOutputs, int offset, int numSamples) noexcept;
    void handle(const command::SwapGraph& cmd) noexcept;
    void handle(const command::StartCapture& cmd) noexcept;
    void handle(const command::StopCapture& cmd) noexcept;
    void retire(RenderGraph* graph) noexcept;
    void panicAll() noexcept;

    static void processTrackTask(void* context, int taskIndex) noexcept;
    void processTrack(int graphIndex) noexcept;
    void renderAudioClips(const RenderTrack& track, SlotState& slot) noexcept;
    void renderMidiClips(const RenderTrack& track, SlotState& slot) noexcept;
    /** This callback's previewed notes for `trackId` (first sub-block only, like live MIDI). */
    void addTargetedMidi(std::uint32_t trackId, juce::MidiBuffer& midi) const noexcept;
    /** Adds the track's input channels to its buffer, for samples [from, to) of the block. */
    void addInput(const RenderTrack& track, SlotState& slot, int from, int to) noexcept;
    /** An audio track's sources: its clips and/or its input, as its monitoring says. */
    void renderAudioTrackSources(const RenderTrack& track, SlotState& slot) noexcept;
    void sumBusSources(const RenderTrack& track, SlotState& slot) noexcept;
    void applyFader(const RenderTrack& track, SlotState& slot) noexcept;
    /** A Master Fader on a bus: its gain and post-fader devices. */
    void applyPostFader(const RenderTrack& track, SlotState& slot) noexcept;
    /** A Master Fader on the main output. */
    void applyMasterFader(int numSamples) noexcept;
    void applyCompensationDelay(const RenderTrack& track, SlotState& slot) noexcept;
    void applyParameterAutomation(const std::vector<ParameterLane>& lanes) noexcept;
    /** The timeline time of the sound that is `latencySamples` late at some point of the graph (the
        block's start time minus that delay, wrapped into the loop): where its automation is read. */
    [[nodiscard]] double automationTime(int latencySamples) const noexcept;
    /** Runs `numChannels` inputs through an alignment delay line into `output`. */
    static void delayInto(InputDelayLine& line, const Sample* const* inputs, int numChannels, juce::AudioBuffer<Sample>& output,
                          int numSamples) noexcept;
    /** The graph's modulators (LFO devices): asks each for its value and moves its targets. */
    void applyModulators(int numSamples) noexcept;
    /** Forgets every modulated volume, pan and send (a new graph brings its own). */
    void clearModulation() noexcept;
    /** Runs a device chain on `numChannels` channels of `buffer`: directly when stereo, otherwise one
        linked instance per channel group (companions take over the primary's parameters). */
    void runChain(const std::vector<RenderDevice>& chain, juce::AudioBuffer<Sample>& buffer, int numChannels,
                  const ChannelGroups& groups, juce::MidiBuffer& midi, juce::AudioBuffer<Sample>* groupScratch) noexcept;
    void applyWideFader(const RenderTrack& track, SlotState& slot, double volume, double pan, double faderTime) noexcept;
    /** The 3D panner's matrix (direct part) and its diffuse gains per output, for the track's
        position at `faderTime` (automation, modulators). */
    ChannelMatrix spatialMatrix(const RenderTrack& track, double faderTime, int numIn, int numOut,
                                std::array<double, kMaxChannels>& diffuse) noexcept;
    /** Where a 3D-panned track is this block (azimuth, elevation, distance, size): its settings, its
        automation or a modulator. Publishes the moving values for the UI. */
    std::array<double, 4> spatialPosition(const RenderTrack& track, double faderTime) noexcept;
    /** The external renderer's outputs: the bed on the first outputs, then each object's channels. */
    void writeRendererOutputs(float* const* outputs, int numOutputs, int offset, int numSamples) noexcept;
    [[nodiscard]] int masterChannels() const noexcept;
    /** The stereo fold-down of `numChannels` channels of `source` into `stereo` (two channels). */
    static void foldDown(const juce::AudioBuffer<Sample>& source, int numChannels, const ChannelMatrix& matrix,
                         juce::AudioBuffer<Sample>& stereo, int numSamples) noexcept;

    void renderMaster(int numSamples) noexcept;
    /** A mono master (graph masterMono): its two channels become their average, on both. */
    void sumMasterToMono(int numSamples) noexcept;
    void writeOutputsAndMeter(float* const* outputs, int numOutputs, int offset, int numSamples) noexcept;
    void captureInputs(int inputOffset, int numSamples) noexcept;
    void publishLoad(Clock::duration elapsed, int numSamples) noexcept;
    void updatePlayHead() noexcept;

    // --- Cross-thread channels -------------------------------------------------------------------
    rt::SpscQueue<EngineCommand> commands_{kCommandQueueCapacity};
    rt::SpscQueue<RenderGraph*> retiredGraphs_{64};
    EngineTelemetry telemetry_;
    TrackTaps taps_;
    std::atomic<int> deviceLatency_{0}; ///< the driver's input + output latency (setDeviceLatency)
    rt::ThreadOwnershipChecker commandProducer_;
    LiveMidiQueue liveMidi_;
    WorkerPool workers_;

    std::atomic<bool> prepared_{false};
    std::atomic<double> publishedSampleRate_{0.0};
    std::atomic<int> publishedBlockSize_{0};
    std::atomic<std::uint64_t> epoch_{0};
    std::atomic<bool> offlineRequested_{false};
    std::atomic<bool> offlineActive_{false};
    std::atomic<bool> liveCallbackActive_{false};

    // --- Configuration: written by prepare(), read-only while rendering ---------------------------
    double sampleRate_ = 0.0;
    int maxBlockSize_ = 0;
    int numChannels_ = 0;
    int numInputs_ = 0;
    juce::AudioBuffer<Sample> masterBus_;   ///< kMaxChannels; the graph's master layout is used
    juce::AudioBuffer<Sample> masterScratch_; ///< a mono master channel group as dual mono

    // Surround monitoring (Preferences > Surround).
    command::SetSurroundMonitoring surround_{};
    dsp::SurroundVirtualizer virtualizer_;
    juce::AudioBuffer<Sample> virtualizerScratch_;
    bool virtualizerDirty_ = true;
    ChannelMatrix deviceMatrix_;       ///< master -> the device's surround channels
    ChannelLayout deviceMatrixFrom_;   ///< (for which master layout,
    int deviceMatrixOutputs_ = -1;     ///<  how many outputs,
    bool deviceMatrixAlsa_ = false;    ///<  and channel order)
    juce::AudioBuffer<Sample> inputBus_; ///< device inputs as 64-bit, for monitoring and capture
    juce::MidiBuffer masterMidi_;
    std::vector<SlotState> slots_;
    std::array<std::atomic<int>, static_cast<std::size_t>(kMaxTracks)> slotChannels_{};     ///< (getSlotCapacity)
    std::array<std::atomic<int>, static_cast<std::size_t>(kMaxTracks)> slotDelaySamples_{};
    void publishSlotCapacity(int slot) noexcept;

    // --- Audio-thread state ----------------------------------------------------------------------
    double positionSeconds_ = 0.0;
    double speed_ = 1.0;
    bool playing_ = false;
    bool ignoreLoop_ = false; ///< offline exports render straight through the loop range
    bool loopEnabled_ = false;
    bool stopAtEnd_ = false;
    bool stoppedAtEnd_ = false; ///< stopped by stopAtEnd_ and not moved since
    double loopStart_ = 0.0;
    double loopEnd_ = 0.0;
    double masterGainTarget_ = 1.0;
    juce::SmoothedValue<Sample, juce::ValueSmoothingTypes::Linear> masterGain_;
    juce::SmoothedValue<Sample, juce::ValueSmoothingTypes::Linear> masterFaderGain_; ///< a Master Fader on the main output
    dsp::TestToneGenerator testTone_;
    PreviewPlayer preview_;
    double smoothedLoad_ = 0.0;
    RenderGraph* graph_ = nullptr; // owned; replaced only via command::SwapGraph
    CaptureSession* capture_ = nullptr;
    juce::MidiBuffer liveBlock_; ///< live MIDI drained this callback (events at offset 0)
    static constexpr int kMaxTargetedMidi = 256;
    std::array<LiveMidiEvent, kMaxTargetedMidi> targetedMidi_{}; ///< this callback's events for one track each
    int numTargetedMidi_ = 0;
    bool liveBlockPending_ = false;
    PlayHead playHead_;
    // What the modulators set this block (NaN: not modulated), by slot.
    std::array<double, kMaxTracks> modulatedVolume_{};
    std::array<double, kMaxTracks> modulatedPan_{};
    std::array<std::array<double, 4>, kMaxTracks> modulatedSpatial_{}; ///< 3D panner (normalised; NaN = none)
    std::array<std::array<double, kMaxModulatedSends>, kMaxTracks> modulatedSends_{};
    double modulatedMaster_ = 0.0;

    // Per-sub-block context read by the worker tasks (written before they are released).
    const std::vector<int>* currentLevel_ = nullptr;
    int currentNumSamples_ = 0;
    double blockStartSeconds_ = 0.0;
    double secondsPerSample_ = 0.0;

    std::array<RenderGraph*, 16> retireBacklog_{};
    std::size_t retireBacklogSize_ = 0;
};

} // namespace dojo::engine
