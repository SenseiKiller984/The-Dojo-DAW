// Importing the sound of a video: decoding it to a WAV file (the built-in AVI reader, FFmpeg) and
// placing it on tracks by its channels (mono: a mono track; stereo: a stereo track; surround: a mono
// track per channel, at its speaker), in step with the movie's video clip.

#include "devices/DeviceRegistry.h"
#include "engine/AudioEngine.h"
#include "engine/EngineController.h"
#include "engine/io/AudioDeviceHost.h"
#include "session/Exporter.h"
#include "session/Project.h"
#include "TestAudio.h"
#include "TestSupport.h"
#include "TestVideo.h"
#include "ui/Commands.h"
#include "ui/EditActions.h"
#include "ui/EditorState.h"
#include "ui/VideoSoundImport.h"
#include "ui/components/ArrangerView.h"
#include "video/VideoMux.h"
#include "video/VideoSound.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <optional>

using namespace dojo;
using namespace dojo::session;
using Catch::Matchers::WithinAbs;
using Set = juce::AudioChannelSet;

namespace
{
constexpr double kRate = 48'000.0;

struct MessageThread
{
    MessageThread() { juce::MessageManager::getInstance(); }
};

/** The application's object graph, without an audio device. */
struct App
{
    App()
        : host(engine)
        , controller(engine, host)
        , project([this](std::unique_ptr<engine::RenderGraph> graph) { controller.publishGraph(std::move(graph)); },
                  [](const juce::ValueTree& d, double, int, juce::String&) { return devices::createBuiltinDevice(device::getType(d)); })
    {
    }

    MessageThread messageThread;
    engine::AudioEngine engine;
    engine::AudioDeviceHost host;
    engine::EngineController controller;
    Project project;
    ui::EditorState editor;
};

juce::AudioBuffer<float> readWav(const juce::File& file, double* rate = nullptr)
{
    juce::AudioFormatManager formats;
    formats.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> reader(formats.createReaderFor(file));
    REQUIRE(reader != nullptr);
    if (rate != nullptr)
        *rate = reader->sampleRate;
    juce::AudioBuffer<float> audio(static_cast<int>(reader->numChannels), static_cast<int>(reader->lengthInSamples));
    reader->read(&audio, 0, audio.getNumSamples(), 0, true, true);
    return audio;
}

/** A Motion-JPEG AVI of `seconds` with PCM sound: channel k holds 0.1 * (k + 1), named `speakers`. */
juce::File aviWithSound(const juce::File& folder, const juce::String& name, int channels, double seconds,
                        const juce::Array<Set::ChannelType>& speakers = {})
{
    const auto picture = test::writeTestVideo(folder.getChildFile(name + " picture.avi"), static_cast<int>(seconds * 10.0), 10.0);
    std::vector<std::vector<float>> data;
    for (int k = 0; k < channels; ++k)
        data.emplace_back(static_cast<std::size_t>(seconds * kRate), 0.1f * static_cast<float>(k + 1));
    video::MuxSettings s;
    s.video = picture;
    s.to = seconds;
    s.audio = test::writeMultichannelWav(folder.getChildFile(name + " sound.wav"), data, kRate);
    s.destination = folder.getChildFile(name + ".avi");
    s.codec = video::MuxAudioCodec::pcm;
    s.speakers = speakers;
    const auto result = video::muxAudioIntoVideo(s);
    INFO(result.getErrorMessage());
    REQUIRE(result.wasOk());
    return s.destination;
}

bool runTool(const juce::StringArray& command)
{
    juce::ChildProcess process;
    if (!process.start(command))
        return false;
    process.readAllProcessOutput();
    return process.waitForProcessToFinish(60'000) && process.getExitCode() == 0;
}

/** Extracts a movie's sound into the project's folder for it. */
video::SoundInfo extract(const Project& project, const juce::File& movie, juce::File& wav)
{
    wav = ui::videoSound::getFileFor(project, movie);
    video::SoundInfo info;
    const auto result = video::extractSound(movie, wav, info);
    INFO(result.getErrorMessage());
    REQUIRE(result.wasOk());
    return info;
}

std::vector<juce::ValueTree> clipsOf(const juce::ValueTree& track)
{
    std::vector<juce::ValueTree> clips;
    for (const auto& c : track)
        if (c.hasType(ids::clip))
            clips.push_back(c);
    return clips;
}
} // namespace

TEST_CASE("A video's sound is decoded to a WAV file: the built-in AVI reader, block by block", "[video][sound]")
{
    test::TempFolder temp;

    SECTION("mono, stereo and 5.1: every channel, its rate and its speakers")
    {
        for (const int channels : {1, 2, 6})
        {
            INFO(channels << " channels");
            const auto movie = aviWithSound(temp.dir, "film" + juce::String(channels), channels, 1.0,
                                            channels == 6 ? juce::Array<Set::ChannelType>{Set::left, Set::right, Set::centre, Set::LFE,
                                                                                         Set::leftSurround, Set::rightSurround}
                                                          : juce::Array<Set::ChannelType>{});
            const auto wav = temp.dir.getChildFile("out" + juce::String(channels) + ".wav");
            std::vector<double> progress;
            video::SoundInfo info;
            const auto result = video::extractSound(movie, wav, info, [&](double p)
                                                    {
                                                        progress.push_back(p);
                                                        return true;
                                                    });
            INFO(result.getErrorMessage());
            REQUIRE(result.wasOk());
            CHECK(info.decoder == "built-in AVI");
            CHECK(info.numChannels == channels);
            CHECK(info.sampleRate == kRate);
            CHECK(info.lengthInSamples == static_cast<juce::int64>(kRate));
            CHECK_THAT(info.getLengthSeconds(), WithinAbs(1.0, 1e-9));
            REQUIRE(info.speakers.size() == channels);
            if (channels == 1)
                CHECK(info.speakers[0] == Set::centre);
            if (channels == 2)
                CHECK(info.speakers == juce::Array<Set::ChannelType>{Set::left, Set::right});
            if (channels == 6) // (5.1's surrounds are its backs in a WAVE mask)
                CHECK(info.speakers
                      == juce::Array<Set::ChannelType>{Set::left, Set::right, Set::centre, Set::LFE, Set::leftSurroundRear, Set::rightSurroundRear});
            REQUIRE_FALSE(progress.empty());
            CHECK(std::is_sorted(progress.begin(), progress.end()));
            CHECK_THAT(progress.back(), WithinAbs(1.0, 1e-9));

            double rate = 0.0;
            const auto audio = readWav(wav, &rate);
            CHECK(rate == kRate);
            REQUIRE(audio.getNumChannels() == channels);
            CHECK(audio.getNumSamples() == static_cast<int>(kRate));
            for (int k = 0; k < channels; ++k)
                CHECK_THAT(audio.getSample(k, 1000), WithinAbs(0.1 * (k + 1), 1e-6)); // (24-bit PCM in the AVI)
        }
    }

    SECTION("cancelled: nothing is left; no sound: says so")
    {
        const auto movie = aviWithSound(temp.dir, "long", 2, 2.0);
        const auto wav = temp.dir.getChildFile("cancelled.wav");
        video::SoundInfo info;
        const auto result = video::extractSound(movie, wav, info, [](double) { return false; });
        CHECK(result.failed());
        CHECK(result.getErrorMessage() == "Cancelled.");
        CHECK_FALSE(wav.exists());

        const auto silent = test::writeTestVideo(temp.dir.getChildFile("silent.avi"), 5, 10.0);
        const auto none = video::extractSound(silent, temp.dir.getChildFile("none.wav"), info);
        CHECK(none.failed());
        CHECK(none.getErrorMessage().contains("no sound"));
        CHECK_FALSE(temp.dir.getChildFile("none.wav").exists());
        CHECK(video::extractSound(movie, movie, info).failed()); // (never over the movie itself)
    }

    SECTION("speakers when a movie names none, or from a WAVE mask")
    {
        CHECK(video::defaultSpeakers(1) == juce::Array<Set::ChannelType>{Set::centre});
        CHECK(video::defaultSpeakers(8)[6] == Set::leftSurroundSide);
        CHECK(video::defaultSpeakers(3) == juce::Array<Set::ChannelType>{Set::unknown, Set::unknown, Set::unknown});
        // 7.1: L R C LFE, backs, sides (bits 0-5, 9, 10).
        const auto seven = video::speakersOfWaveMask(0x63f, 8);
        CHECK(seven == juce::Array<Set::ChannelType>{Set::left, Set::right, Set::centre, Set::LFE, Set::leftSurroundRear,
                                                    Set::rightSurroundRear, Set::leftSurroundSide, Set::rightSurroundSide});
        CHECK(video::speakersOfWaveMask(0x3, 3)[2] == Set::unknown); // (more channels than the mask names)
    }
}

TEST_CASE("A video's sound through FFmpeg: PCM 5.1 and 7.1 named by speaker, AAC in step with the picture", "[video][sound][ffmpeg]")
{
#if !DOJO_HAS_FFMPEG
    SKIP("built without FFmpeg");
#else
    test::TempFolder temp;
    const auto make = [&](const juce::String& name, const juce::StringArray& audioArgs, const juce::String& layout) -> std::optional<juce::File>
    {
        // Two seconds of picture (Motion-JPEG, which every FFmpeg build can write) and sound: channel
        // k holds 0.1 * (k + 1) from 0.5 s on (silence before: where the sound starts is seen).
        juce::StringArray levels;
        for (int k = 0; k < layout.upToFirstOccurrenceOf("|", false, false).getIntValue(); ++k)
            levels.add("if(gte(t\\,0.5)\\," + juce::String(0.1 * (k + 1), 2) + "\\,0)");
        const auto file = temp.dir.getChildFile(name);
        juce::StringArray command{"ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc=size=64x48:rate=10:duration=2", "-f", "lavfi", "-i",
                                  "aevalsrc=" + levels.joinIntoString("|") + ":c=" + layout.fromFirstOccurrenceOf("|", false, false)
                                      + ":s=48000:d=2",
                                  "-c:v", "mjpeg"};
        command.addArray(audioArgs);
        command.add(file.getFullPathName());
        if (!runTool(command) || !file.existsAsFile())
            return std::nullopt;
        return file;
    };

    const auto five = make("five.mkv", {"-c:a", "pcm_f32le"}, "6|5.1");
    const auto seven = make("seven.mov", {"-c:a", "pcm_f32le"}, "8|7.1");
    const auto aac = make("mono.mp4", {"-c:a", "aac", "-b:a", "128k"}, "1|mono");
    if (!five || !seven || !aac)
        SKIP("no ffmpeg tool to make the test movies");

    video::SoundInfo info;
    const auto wav = temp.dir.getChildFile("out.wav");

    // 5.1 in a Matroska file: the six channels as they were, named.
    REQUIRE(video::extractSound(*five, wav, info).wasOk());
    CHECK(info.decoder == "FFmpeg");
    CHECK(info.numChannels == 6);
    CHECK(info.speakers == juce::Array<Set::ChannelType>{Set::left, Set::right, Set::centre, Set::LFE, Set::leftSurroundRear, Set::rightSurroundRear});
    auto audio = readWav(wav);
    REQUIRE(audio.getNumChannels() == 6);
    CHECK_THAT(static_cast<double>(audio.getNumSamples()), WithinAbs(2.0 * kRate, 2.0));
    for (int k = 0; k < 6; ++k)
    {
        CHECK_THAT(audio.getSample(k, static_cast<int>(0.4 * kRate)), WithinAbs(0.0, 1e-6));
        CHECK_THAT(audio.getSample(k, static_cast<int>(1.0 * kRate)), WithinAbs(0.1 * (k + 1), 1e-6));
    }

    // 7.1 in a QuickTime file: the backs and the sides.
    REQUIRE(video::extractSound(*seven, wav, info).wasOk());
    CHECK(info.numChannels == 8);
    CHECK(info.speakers.contains(Set::leftSurroundSide));
    CHECK(info.speakers.contains(Set::rightSurroundRear));
    audio = readWav(wav);
    REQUIRE(audio.getNumChannels() == 8);
    for (int k = 0; k < 8; ++k)
        CHECK_THAT(audio.getSample(k, static_cast<int>(1.0 * kRate)), WithinAbs(0.1 * (k + 1), 1e-6));

    // AAC (mono): its encoder's priming is left out, so the sound starts at 0.5 s as it did.
    REQUIRE(video::extractSound(*aac, wav, info).wasOk());
    CHECK(info.numChannels == 1);
    CHECK(info.speakers == juce::Array<Set::ChannelType>{Set::centre});
    audio = readWav(wav);
    CHECK_THAT(static_cast<double>(audio.getNumSamples()), WithinAbs(2.0 * kRate, 1100.0));
    CHECK(std::abs(audio.getSample(0, static_cast<int>(0.40 * kRate))) < 0.02);
    CHECK_THAT(audio.getSample(0, static_cast<int>(1.0 * kRate)), WithinAbs(0.1, 0.02));
#endif
}

TEST_CASE("A video's sound goes on tracks by its channels: mono, stereo, or a mono track per surround channel", "[ui][video][sound]")
{
    test::TempFolder temp;
    App app;
    auto& session = app.project.getSession();
    app.project.saveAs(temp.dir.getChildFile("Film Score.dojo"));
    CHECK(ui::videoSound::getFolder(app.project) == temp.dir.getChildFile("Film Score Audio from Video"));

    SECTION("mono: one mono track; stereo: one stereo track")
    {
        const auto mono = aviWithSound(temp.dir, "Voice", 1, 1.0);
        juce::File wav;
        auto info = extract(app.project, mono, wav);
        CHECK(wav.getParentDirectory() == ui::videoSound::getFolder(app.project));
        CHECK(wav.getFileName() == "Voice (audio).wav");
        ui::videoSound::Placement at;
        at.start = 2.0;
        juce::String error;
        auto tracks = ui::videoSound::place(app.project, app.editor, mono, wav, info, at, error);
        REQUIRE(tracks.size() == 1);
        CHECK(track::getName(tracks[0]) == "Voice");
        CHECK(track::getFormat(tracks[0]) == TrackFormat::mono);
        auto clips = clipsOf(tracks[0]);
        REQUIRE(clips.size() == 1);
        CHECK(clip::getFile(clips[0]) == wav);
        CHECK_THAT(clip::getStart(clips[0]), WithinAbs(2.0, 1e-9));
        CHECK_THAT(clip::getLength(clips[0]), WithinAbs(1.0, 1e-9));
        CHECK(session.findWholeFileClip(wav).isValid());
        CHECK(app.editor.isTrackSelected(track::getId(tracks[0])));

        const auto stereo = aviWithSound(temp.dir, "Music", 2, 1.5);
        info = extract(app.project, stereo, wav);
        tracks = ui::videoSound::place(app.project, app.editor, stereo, wav, info, at, error);
        REQUIRE(tracks.size() == 1);
        CHECK(track::getFormat(tracks[0]) == TrackFormat::stereo);
        REQUIRE(clipsOf(tracks[0]).size() == 1);
        CHECK(clip::getSourceChannel(clipsOf(tracks[0])[0]) < 0); // (both channels)
        CHECK_THAT(clip::getLength(clipsOf(tracks[0])[0]), WithinAbs(1.5, 1e-9));
    }

    SECTION("5.1: six mono tracks, each its channel, at its speaker; one undo takes them away")
    {
        const auto movie = aviWithSound(temp.dir, "Trailer", 6, 1.0,
                                        {Set::left, Set::right, Set::centre, Set::LFE, Set::leftSurround, Set::rightSurround});
        juce::File wav;
        const auto info = extract(app.project, movie, wav);
        const auto before = session.getAllTracks().size();
        ui::videoSound::Placement at;
        juce::String error;
        const auto tracks = ui::videoSound::place(app.project, app.editor, movie, wav, info, at, error);
        REQUIRE(tracks.size() == 6);
        const juce::StringArray names{"Trailer.L", "Trailer.R", "Trailer.C", "Trailer.LFE", "Trailer.Ls", "Trailer.Rs"};
        const double pans[] = {-1.0, 1.0, 0.0, 0.0, -1.0, 1.0};
        for (int k = 0; k < 6; ++k)
        {
            INFO(names[k]);
            const auto& t = tracks[static_cast<std::size_t>(k)];
            CHECK(track::getName(t) == names[k]);
            CHECK(track::getFormat(t) == TrackFormat::mono);
            const auto clips = clipsOf(t);
            REQUIRE(clips.size() == 1);
            CHECK(clip::getSourceChannel(clips[0]) == k);
            CHECK_THAT(track::getPan(t), WithinAbs(pans[k], 1e-9));
            CHECK(app.editor.isTrackSelected(track::getId(t)));
        }
        CHECK_THAT(track::getPanCentre(tracks[2]), WithinAbs(1.0, 1e-9));  // (the centre speaker)
        CHECK_THAT(track::getPanFrontRear(tracks[4]), WithinAbs(1.0, 1e-9)); // (5.1's surrounds: at the back)
        CHECK_THAT(track::getPanFrontRear(tracks[0]), WithinAbs(-1.0, 1e-9));

        session.getUndoManager().undo();
        CHECK(session.getAllTracks().size() == before);
    }

    SECTION("7.1: the sides are the surrounds, the backs the rears")
    {
        const auto movie = aviWithSound(temp.dir, "Opera", 8, 1.0,
                                        {Set::left, Set::right, Set::centre, Set::LFE, Set::leftSurroundSide, Set::rightSurroundSide,
                                         Set::leftSurroundRear, Set::rightSurroundRear});
        juce::File wav;
        const auto info = extract(app.project, movie, wav);
        juce::String error;
        const auto tracks = ui::videoSound::place(app.project, app.editor, movie, wav, info, {}, error);
        REQUIRE(tracks.size() == 8);
        // (in the WAVE order the AVI keeps: backs before sides)
        CHECK(track::getName(tracks[4]) == "Opera.Lrs");
        CHECK(track::getName(tracks[6]) == "Opera.Ls");
        CHECK_THAT(track::getPanFrontRear(tracks[4]), WithinAbs(1.0, 1e-9));
        CHECK_THAT(track::getPanFrontRear(tracks[6]), WithinAbs(0.0, 1e-9));
        CHECK(ui::videoSound::channelLabel(video::defaultSpeakers(3), 2) == "Ch 3");
    }

    SECTION("in step with the movie's video clip, below its track")
    {
        const auto movie = aviWithSound(temp.dir, "Scene", 2, 3.0);
        juce::String error;
        auto videoClip = ui::actions::importVideo(session, app.editor, movie, 4.0, {}, error);
        REQUIRE(videoClip.isValid());
        clip::setOffset(videoClip, 0.5, nullptr);
        clip::setLength(videoClip, 2.0, nullptr);
        auto audioTrack = session.addTrack("Dialogue");
        app.editor.selectTrack(track::getId(audioTrack));
        app.editor.setSelectedClips({});

        const auto placement = ui::videoSound::placementFor(session, app.editor, movie, 10.0);
        CHECK_THAT(placement.start, WithinAbs(4.0, 1e-9));
        CHECK_THAT(placement.offset, WithinAbs(0.5, 1e-9));
        CHECK_THAT(placement.length, WithinAbs(2.0, 1e-9));
        CHECK(placement.after == session.getTrackOf(videoClip));

        juce::File wav;
        const auto info = extract(app.project, movie, wav);
        const auto tracks = ui::videoSound::place(app.project, app.editor, movie, wav, info, placement, error);
        REQUIRE(tracks.size() == 1);
        CHECK(session.indexOf(tracks[0]) == session.indexOf(session.getTrackOf(videoClip)) + 1);
        const auto c = clipsOf(tracks[0]).at(0);
        CHECK_THAT(clip::getStart(c), WithinAbs(4.0, 1e-9));
        CHECK_THAT(clip::getOffset(c), WithinAbs(0.5, 1e-9));
        CHECK_THAT(clip::getLength(c), WithinAbs(2.0, 1e-9));

        // Without a video clip of it: at the given time, below the selected track.
        CHECK(app.editor.getSelectedTrack() == track::getId(tracks[0])); // (the new track is selected)
        app.editor.selectTrack(track::getId(audioTrack));
        const auto other = aviWithSound(temp.dir, "Other", 1, 1.0);
        const auto loose = ui::videoSound::placementFor(session, app.editor, other, 7.5);
        CHECK_THAT(loose.start, WithinAbs(7.5, 1e-9));
        CHECK(loose.after == audioTrack);
        CHECK(ui::videoSound::getFileFor(app.project, movie).getFileName() == "Scene (audio) 2.wav"); // (the first is taken)
    }

    SECTION("each track plays its own channel")
    {
        const auto movie = aviWithSound(temp.dir, "Mix", 6, 1.0,
                                        {Set::left, Set::right, Set::centre, Set::LFE, Set::leftSurround, Set::rightSurround});
        juce::File wav;
        const auto info = extract(app.project, movie, wav);
        juce::String error;
        REQUIRE(app.project.getAssets().loadNow(wav, error) != nullptr);
        const auto tracks = ui::videoSound::place(app.project, app.editor, movie, wav, info, {}, error);
        REQUIRE(tracks.size() == 6);

        // A mono master and one track at a time: the centred ones (C 0.3, LFE 0.4) at their level, a
        // side (L 0.1) at half of it (all of it on one side, averaged with silence).
        session.setMasterFormat(TrackFormat::mono);
        for (const auto& [index, expected] : {std::pair{2, 0.3}, std::pair{3, 0.4}, std::pair{0, 0.05}})
        {
            INFO("track " << track::getName(tracks[static_cast<std::size_t>(index)]));
            for (std::size_t k = 0; k < tracks.size(); ++k)
                track::setMuted(tracks[k], static_cast<int>(k) != index, nullptr);
            Exporter exporter(app.project, app.controller);
            std::optional<juce::Result> result;
            exporter.onFinished = [&](const juce::Result& r, const juce::Array<juce::File>&) { result = r; };
            ExportSettings settings;
            settings.startSeconds = 0.0;
            settings.endSeconds = 1.0;
            settings.bitDepth = 32;
            settings.destination = temp.dir.getChildFile("mix" + juce::String(index) + ".wav");
            REQUIRE(exporter.start(settings).isEmpty());
            REQUIRE(test::pumpMessagesUntil([&] { return result.has_value(); }, 30'000));
            REQUIRE(result->wasOk());
            const auto mix = readWav(settings.destination);
            REQUIRE(mix.getNumChannels() == 1);
            CHECK_THAT(mix.getSample(0, static_cast<int>(0.5 * kRate)), WithinAbs(expected, 1e-4));
        }
    }
}

TEST_CASE("A movie dropped on an audio track brings its sound there; elsewhere it is a video clip", "[ui][video][sound]")
{
    test::TempFolder temp;
    App app;
    auto& session = app.project.getSession();
    auto dialogue = session.addTrack("Dialogue");
    ui::ArrangerView arranger(app.project, app.controller, app.editor);
    arranger.setSize(1600, 700);
    const auto movie = aviWithSound(temp.dir, "Take", 2, 1.0);

    juce::Array<juce::File> asked;
    juce::ValueTree askedAfter;
    double askedAt = -1.0;
    arranger.onImportVideoSound = [&](const juce::Array<juce::File>& movies, double seconds, const juce::ValueTree& after, const juce::ValueTree& clip)
    {
        asked = movies;
        askedAt = seconds;
        askedAfter = after;
        CHECK_FALSE(clip.isValid());
    };

    // On the audio track's lane: its sound, below that track (no video clip made).
    const auto lane = arranger.getTrackHeaderArea(dialogue);
    const int laneX = lane.getRight() + 200;
    arranger.filesDropped({movie.getFullPathName()}, laneX, lane.getCentreY());
    REQUIRE(asked.size() == 1);
    CHECK(asked[0] == movie);
    CHECK(askedAfter == dialogue);
    CHECK(askedAt >= 0.0);
    for (const auto& t : session.getAllTracks())
        CHECK(track::getKind(t) != TrackKind::video);

    // Below the tracks: a video clip, as before.
    asked.clear();
    arranger.filesDropped({movie.getFullPathName()}, laneX, 690);
    CHECK(asked.isEmpty());
    bool video = false;
    for (const auto& t : session.getAllTracks())
        video = video || track::getKind(t) == TrackKind::video;
    CHECK(video);
}

TEST_CASE("Import Audio from Video is a File menu command", "[ui][video][sound]")
{
    // (the command's id follows the others; its job runs with a progress window, checked in the app)
    CHECK(ui::commands::importVideoSound > ui::commands::showLicense);
    test::TempFolder temp;
    CHECK(video::isVideoFile(temp.dir.getChildFile("a.mkv")));
    CHECK(video::isVideoFile(temp.dir.getChildFile("a.MP4")));
}
