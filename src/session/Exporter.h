#pragma once

#include "engine/Capture.h"
#include "engine/EngineController.h"
#include "engine/RealtimeHandoff.h"
#include "session/Project.h"
#include "video/VideoMux.h"

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_events/juce_events.h>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

namespace dojo::session
{

struct ExportSettings
{
    enum class Format
    {
        wav,
        flac,
        mp3,
        admBwf, ///< ADM BWF (ITU-R BS.2076 in a BW64 file): the bed and the object tracks, offline
        video,  ///< the mix in the movie: a copy of the video clip's movie with the mix as its sound
    };

    juce::File destination; ///< the mix; stems are written next to it as "<name> - <track>.<ext>"
    Format format = Format::wav;
    int bitDepth = 24;          ///< WAV: 16, 24 or 32 (float); FLAC: 16 or 24
    int mp3QualityIndex = 4;    ///< index into LameMp3Format::getQualityOptions() (256 kbps)
    double startSeconds = 0.0;
    double endSeconds = 0.0;
    double tailSeconds = 2.0;   ///< rendered after the end so reverbs and delays ring out
    bool realtime = false;      ///< play through the audio device and capture, instead of offline
    bool includeMix = true;
    bool includeStems = false;  ///< one file per track (its own post-fader output)
    video::MuxAudioCodec videoAudio = video::MuxAudioCodec::aac; ///< video: the mix's codec in the movie
    int aacBitrate = 320000;    ///< video: AAC bits a second for each pair of channels (stereo: in all; 5.1: x3)
};

/**
    Bounces the project to audio files.

    Video (the mix in the movie): the session's video clip's movie copied with the mix as its only
    sound (video::muxAudioIntoVideo: the picture's packets as they are, no re-encoding). The mix is
    rendered for exactly the clip's stretch of the timeline, from the movie's key frame at or before
    the clip's start (so the copy can start there), into a temporary WAV beside the destination,
    then muxed (AAC or PCM).

    ADM BWF (Dolby Atmos masters, ITU-R BS.2076): one BW64 file holding the bed (the master's
    channels, every track that is not an object) and each object track's own channel(s), with the
    ADM metadata: the programme, the bed's common definition, and every object's position block by
    block (Cartesian x, y, z, size, gain) as it moved, sample-aligned. The graph is compiled with the
    objects apart for the export (and put back after). It renders offline on the export thread
    (tracks in parallel on the engine's workers) while a writer thread encodes and writes the audio.

    Offline: live processing is paused (the device outputs silence) and an export thread renders the
    graph as fast as the CPU allows, through the very same engine code as playback (devices are put
    into non-real-time mode). Real-time: the project plays through the audio device while the mix and
    stems are captured — for hardware inserts or plug-ins that must run in real time.

    Either way the output is aligned to the timeline (the graph's plug-in latency is skipped), and
    stems are each track's own post-fader output. Message thread API; onFinished arrives on the
    message thread.
*/
class Exporter final : private juce::Thread, private juce::Timer
{
public:
    Exporter(Project& project, engine::EngineController& controller);
    ~Exporter() override;
    Exporter(const Exporter&) = delete;
    Exporter& operator=(const Exporter&) = delete;

    /** Starts an export. Returns an error message, or an empty string if it started. */
    juce::String start(const ExportSettings& settings);
    void cancel();

    [[nodiscard]] bool isRunning() const noexcept { return running_; }
    [[nodiscard]] double getProgress() const noexcept { return progress_.load(std::memory_order_relaxed); }

    /** Called on the message thread when an export ends (ok, failed or cancelled). */
    std::function<void(const juce::Result&, const juce::Array<juce::File>& filesWritten)> onFinished;

    [[nodiscard]] static juce::String getFileExtension(ExportSettings::Format format);
    /** Creates a writer for `file` (replacing it). Null with `error` set on failure. A multichannel
        WAV gets the channel mask of `layout` when its order is the WAV standard one (3.1, 5.1,
        5.1.4); other orders (7.1, 7.1.4, 9.1.6, Dolby Digital, DTS) are written as discrete
        channels in the format's own order. FLAC holds up to 8 channels. */
    static std::unique_ptr<juce::AudioFormatWriter> createWriter(const juce::File& file, const ExportSettings& settings,
                                                                 double sampleRate, int numChannels, juce::String& error,
                                                                 const engine::ChannelLayout* layout = nullptr);
    /** The channel set a WAV of `layout` declares (see createWriter). */
    [[nodiscard]] static juce::AudioChannelSet wavChannelSet(const engine::ChannelLayout& layout);
    /** The video clip a video export puts the mix under (the first on the first video track that
        plays: active, not muted), or an invalid tree. */
    [[nodiscard]] static juce::ValueTree findVideoClip(const Session& session);
    /** The AAC rate a video export asks for: ExportSettings::aacBitrate for each pair of channels
        (stereo: 320 kbps; 5.1: 960 kbps). */
    [[nodiscard]] static int videoAacBitrate(const ExportSettings& settings, int channels) noexcept;
    /** The speakers of a layout, channel by channel, as a movie's sound names them (see
        video::MuxSettings::speakers). */
    [[nodiscard]] static juce::Array<juce::AudioChannelSet::ChannelType> movieSpeakers(const engine::ChannelLayout& layout);
    /** The stem file for a track. */
    [[nodiscard]] static juce::File getStemFile(const ExportSettings& settings, const juce::String& trackName);

private:
    struct Target
    {
        int slot = -1; ///< -1 = the mix
        juce::File file;
        int channels = 2;                ///< channels written (a surround mix or stem has one per speaker)
        engine::ChannelLayout layout;    ///< the signal's channels (a stem: its track's destination's)
        bool foldDown = false;           ///< a surround stem into a stereo-only format (MP3)
        bool monoSum = false;            ///< a one-channel stem (into a mono master): its two sides averaged
        /** How late its signal is (delay compensation): this much of the start is skipped, so the
            file lines up with the timeline. The mix: the whole graph's latency; a stem: its own
            track's output (after its compensation delay). */
        int latency = 0;
        std::unique_ptr<juce::AudioFormatWriter> writer;          // offline
        std::shared_ptr<engine::CaptureStream> stream;             // real-time
    };

    struct AdmExport;
    struct VideoExport;
    void run() override;          // offline render thread
    void muxVideo();              // (after the mix: into the movie)
    juce::String prepareVideo();
    void runAdm();                // (the same, for an ADM BWF file)
    juce::String prepareAdm(double sampleRate);
    void timerCallback() override; // real-time progress / completion
    juce::String prepareTargets(double sampleRate, bool forStreams);
    void finishOffline();
    void finishRealtime();
    void complete(const juce::Result& result);

    Project& project_;
    engine::EngineController& controller_;
    ExportSettings settings_;
    std::vector<Target> targets_;
    engine::DiskWriterThread diskWriter_;
    std::unique_ptr<engine::CaptureSession> capture_;

    bool running_ = false;
    bool preparedForExport_ = false;
    bool realtimeStopping_ = false;
    std::uint32_t stopCountBefore_ = 0;
    std::uint64_t graphSerial_ = 0;
    int latency_ = 0;       ///< at the master output
    int stemLatency_ = 0;   ///< at the master input (stems whose own latency is unknown)
    int longestLatency_ = 0; ///< of all targets: how much longer than the range is rendered
    double sampleRate_ = 48000.0;
    double speed_ = 1.0;
    double previousPosition_ = 0.0;
    std::atomic<double> progress_{0.0};
    std::atomic<bool> failed_{false};
    juce::String error_;
    std::shared_ptr<int> alive_ = std::make_shared<int>(0); ///< guards async completion after destruction
    std::unique_ptr<AdmExport> adm_;
    std::unique_ptr<VideoExport> video_;
    int objectRenderingBefore_ = 0; ///< (GraphBuilder::ObjectRendering, put back after an ADM export)
};

} // namespace dojo::session
