#pragma once

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_core/juce_core.h>

#include <functional>

namespace dojo::video
{

/** A movie's sound: its channels, rate and speakers. */
struct SoundInfo
{
    int numChannels = 0;
    double sampleRate = 0.0;
    /** Frames written (after extractSound), from the movie's time zero. */
    juce::int64 lengthInSamples = 0;
    /** Each channel's speaker, in the movie's channel order (`unknown` where the movie does not say
        and its channel count does not tell). */
    juce::Array<juce::AudioChannelSet::ChannelType> speakers;
    /** What decoded it: "FFmpeg", "Media Foundation" or "built-in AVI". */
    juce::String decoder;

    [[nodiscard]] double getLengthSeconds() const noexcept { return sampleRate > 0.0 ? static_cast<double>(lengthInSamples) / sampleRate : 0.0; }
};

/** Where a movie's sound goes as it is decoded, a block at a time (on the decoding thread). */
struct SoundSink
{
    /** Once, before any sound: what it is. False stops the decoding. */
    std::function<bool(const SoundInfo& info)> begin;
    /** `frames` frames, one pointer per channel. False stops the decoding. */
    std::function<bool(const float* const* channels, int frames)> write;
    /** How far through the movie (0..1). False stops the decoding (a cancel). */
    std::function<bool(double)> progress;
};

/**
    Decodes the sound of a movie (MP4, MOV, MKV, WebM, AVI, ...: its main audio stream) block by
    block into `sink`, from the movie's time zero (where its picture starts): an encoder's priming
    that the movie places before zero is left out, a late start is preceded by silence. Never holds
    more than a block of it.
      - The built-in AVI reader (PCM sound in an AVI; every platform)
      - FFmpeg (Linux, where it is installed): any codec it knows
      - Media Foundation (Windows): AAC, MP3, AC-3 / E-AC-3 (where Windows has the decoder), PCM...
    False with `error` set if the movie has no sound, or nothing here decodes it, or `sink` stopped.
*/
[[nodiscard]] bool readSound(const juce::File& movie, const SoundSink& sink, juce::String& error);

/**
    Writes the sound of a movie into a WAV file (32-bit float; the movie's channels in its own order,
    and its rate). `info` says what was written. `progress` (0..1) is called on this thread; return
    false from it to cancel. On failure (or a cancel) nothing is left at `wav`.
*/
[[nodiscard]] juce::Result extractSound(const juce::File& movie, const juce::File& wav, SoundInfo& info,
                                        const std::function<bool(double)>& progress = {});

/** The speakers of a channel count when a movie names none: mono (centre), stereo, and the WAVE
    defaults for 5.1 (L R C LFE and the backs) and 7.1 (and the sides); otherwise unknown. */
[[nodiscard]] juce::Array<juce::AudioChannelSet::ChannelType> defaultSpeakers(int numChannels);

/** The speakers of a WAVE channel mask (WAVEFORMATEXTENSIBLE's, Media Foundation's), in bit order,
    for `numChannels` channels (the rest unknown); the defaults when the mask is 0. */
[[nodiscard]] juce::Array<juce::AudioChannelSet::ChannelType> speakersOfWaveMask(std::uint32_t mask, int numChannels);

} // namespace dojo::video
