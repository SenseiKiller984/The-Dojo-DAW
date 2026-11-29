#include "video/VideoSound.h"

#include "video/MuxBackends.h"

#include <juce_audio_formats/juce_audio_formats.h>

#include <algorithm>
#include <iterator>
#include <vector>

namespace dojo::video
{

namespace detail
{
SoundFeeder::SoundFeeder(const SoundSink& sink, int numChannels)
    : sink_(sink)
    , channels_(std::max(1, numChannels))
{
}

void SoundFeeder::setLead(juce::int64 leadFrames) noexcept
{
    silence_ = std::max<juce::int64>(0, leadFrames);
    skip_ = std::max<juce::int64>(0, -leadFrames);
}

bool SoundFeeder::flushSilence()
{
    if (silence_ <= 0)
        return true;
    constexpr int block = 4096;
    juce::AudioBuffer<float> zeros(channels_, block);
    zeros.clear();
    while (silence_ > 0)
    {
        const auto n = static_cast<int>(std::min<juce::int64>(silence_, block));
        if (sink_.write && !sink_.write(zeros.getArrayOfReadPointers(), n))
            return false;
        silence_ -= n;
    }
    return true;
}

bool SoundFeeder::writePlanar(const float* const* channels, int frames)
{
    if (frames <= 0)
        return true;
    if (!flushSilence())
        return false;
    int start = 0;
    if (skip_ > 0)
    {
        start = static_cast<int>(std::min<juce::int64>(skip_, frames));
        skip_ -= start;
    }
    if (start >= frames)
        return true;
    std::vector<const float*> from(static_cast<std::size_t>(channels_));
    for (int c = 0; c < channels_; ++c)
        from[static_cast<std::size_t>(c)] = channels[c] + start;
    return !sink_.write || sink_.write(from.data(), frames - start);
}

bool SoundFeeder::writeInterleaved(const float* interleaved, int frames)
{
    if (frames <= 0)
        return true;
    scratch_.setSize(channels_, frames, false, false, true);
    for (int c = 0; c < channels_; ++c)
    {
        float* to = scratch_.getWritePointer(c);
        for (int i = 0; i < frames; ++i)
            to[i] = interleaved[static_cast<std::size_t>(i) * static_cast<std::size_t>(channels_) + static_cast<std::size_t>(c)];
    }
    return writePlanar(scratch_.getArrayOfReadPointers(), frames);
}
} // namespace detail

juce::Array<juce::AudioChannelSet::ChannelType> defaultSpeakers(int numChannels)
{
    using T = juce::AudioChannelSet;
    juce::Array<T::ChannelType> speakers;
    switch (numChannels)
    {
    case 1: speakers = {T::centre}; break;
    case 2: speakers = {T::left, T::right}; break;
    case 6: speakers = {T::left, T::right, T::centre, T::LFE, T::leftSurroundRear, T::rightSurroundRear}; break;
    case 8:
        speakers = {T::left, T::right, T::centre, T::LFE, T::leftSurroundRear, T::rightSurroundRear, T::leftSurroundSide, T::rightSurroundSide};
        break;
    default:
        for (int c = 0; c < numChannels; ++c)
            speakers.add(T::unknown);
        break;
    }
    return speakers;
}

juce::Array<juce::AudioChannelSet::ChannelType> speakersOfWaveMask(std::uint32_t mask, int numChannels)
{
    using T = juce::AudioChannelSet;
    if (mask == 0)
        return defaultSpeakers(numChannels);
    // The WAVE speaker bits, in order (SPEAKER_FRONT_LEFT ... SPEAKER_TOP_BACK_RIGHT).
    static constexpr T::ChannelType bits[] = {T::left,           T::right,          T::centre,            T::LFE,
                                              T::leftSurroundRear, T::rightSurroundRear, T::leftCentre,    T::rightCentre,
                                              T::centreSurround, T::leftSurroundSide, T::rightSurroundSide, T::topMiddle,
                                              T::topFrontLeft,   T::topFrontCentre,   T::topFrontRight,    T::topRearLeft,
                                              T::topRearCentre,  T::topRearRight};
    juce::Array<T::ChannelType> speakers;
    for (int bit = 0; bit < static_cast<int>(std::size(bits)) && speakers.size() < numChannels; ++bit)
        if ((mask & (1u << bit)) != 0)
            speakers.add(bits[bit]);
    while (speakers.size() < numChannels)
        speakers.add(T::unknown);
    return speakers;
}

bool readSound(const juce::File& movie, const SoundSink& sink, juce::String& error)
{
    error.clear();
    if (!movie.existsAsFile())
    {
        error = movie.getFullPathName() + " is not there.";
        return false;
    }
    // An AVI with PCM sound (the built-in reader); anything else goes to the platform's decoder.
    bool stopped = false;
    if (movie.hasFileExtension("avi") && detail::readAviSound(movie, sink, error, stopped))
        return true;
    if (stopped)
        return false;
#if DOJO_HAS_FFMPEG
    error.clear();
    return detail::readSoundWithFfmpeg(movie, sink, error);
#elif JUCE_WINDOWS
    error.clear();
    return detail::readSoundWithMediaFoundation(movie, sink, error);
#else
    if (error.isEmpty() || !movie.hasFileExtension("avi"))
        error = "Decoding the sound of " + movie.getFileName() + " needs FFmpeg (install libavformat and libavcodec).";
    return false;
#endif
}

juce::Result extractSound(const juce::File& movie, const juce::File& wav, SoundInfo& info, const std::function<bool(double)>& progress)
{
    info = {};
    if (wav == movie)
        return juce::Result::fail("That would write over the movie itself.");
    if (!wav.getParentDirectory().createDirectory())
        return juce::Result::fail("Could not create " + wav.getParentDirectory().getFullPathName());

    std::unique_ptr<juce::AudioFormatWriter> writer;
    juce::String writeError;
    bool cancelled = false;
    SoundSink sink;
    sink.begin = [&](const SoundInfo& found)
    {
        info = found;
        info.lengthInSamples = 0;
        wav.deleteFile();
        std::unique_ptr<juce::OutputStream> stream = std::make_unique<juce::FileOutputStream>(wav);
        if (static_cast<juce::FileOutputStream*>(stream.get())->failedToOpen())
        {
            writeError = "Could not write " + wav.getFullPathName();
            return false;
        }
        using Set = juce::AudioChannelSet;
        const auto layout = found.numChannels == 1 ? Set::mono() : found.numChannels == 2 ? Set::stereo() : Set::discreteChannels(found.numChannels);
        juce::WavAudioFormat format;
        writer = format.createWriterFor(stream, juce::AudioFormatWriterOptions{}
                                                    .withSampleRate(found.sampleRate)
                                                    .withNumChannels(found.numChannels)
                                                    .withBitsPerSample(32)
                                                    .withSampleFormat(juce::AudioFormatWriterOptions::SampleFormat::floatingPoint)
                                                    .withChannelLayout(layout));
        if (writer == nullptr)
            writeError = "Could not write a " + juce::String(found.numChannels) + "-channel WAV file at " + juce::String(found.sampleRate) + " Hz.";
        return writer != nullptr;
    };
    sink.write = [&](const float* const* channels, int frames)
    {
        if (writer == nullptr || !writer->writeFromFloatArrays(channels, info.numChannels, frames))
        {
            writeError = "Writing " + wav.getFileName() + " failed (is the disk full?).";
            return false;
        }
        info.lengthInSamples += frames;
        return true;
    };
    sink.progress = [&](double p)
    {
        if (progress && !progress(juce::jlimit(0.0, 1.0, p)))
            cancelled = true;
        return !cancelled;
    };

    juce::String error;
    const bool ok = readSound(movie, sink, error);
    writer.reset(); // (closes the file: its header gets the final length)
    if (!ok || cancelled || writeError.isNotEmpty() || info.lengthInSamples <= 0)
    {
        wav.deleteFile();
        if (cancelled)
            return juce::Result::fail("Cancelled.");
        if (writeError.isNotEmpty())
            return juce::Result::fail(writeError);
        return juce::Result::fail(error.isNotEmpty() ? error : movie.getFileName() + " has no sound.");
    }
    if (progress)
        progress(1.0);
    return juce::Result::ok();
}

} // namespace dojo::video
