#include "ui/VideoSoundImport.h"

#include "engine/ChannelLayout.h"
#include "session/Session.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <optional>
#include <set>
#include <utility>

namespace dojo::ui::videoSound
{
namespace
{
using ChannelType = juce::AudioChannelSet::ChannelType;
using Set = juce::AudioChannelSet;

bool hasSides(const juce::Array<ChannelType>& speakers)
{
    return speakers.contains(Set::leftSurroundSide) || speakers.contains(Set::rightSurroundSide);
}

/** The engine's speaker for a channel (to name its track and place it), if it has one. A back pair
    is the rear pair where the movie has sides too (7.1), otherwise the surrounds (5.1). A lone
    channel (mono) has none. */
std::optional<engine::Speaker> speakerOf(const juce::Array<ChannelType>& speakers, int channel)
{
    using S = engine::Speaker;
    const auto type = speakers[channel];
    if (speakers.size() == 1)
        return std::nullopt;
    if (type == Set::leftSurroundRear || type == Set::rightSurroundRear)
    {
        const bool left = type == Set::leftSurroundRear;
        if (hasSides(speakers))
            return left ? S::leftRear : S::rightRear;
        return left ? S::leftSurround : S::rightSurround;
    }
    // (a table rather than a switch: JUCE's enum has a hundred ambisonic and discrete values)
    static constexpr std::pair<ChannelType, S> names[] = {
        {Set::left, S::left},
        {Set::right, S::right},
        {Set::centre, S::centre},
        {Set::LFE, S::lfe},
        {Set::leftSurround, S::leftSurround},
        {Set::rightSurround, S::rightSurround},
        {Set::leftSurroundSide, S::leftSurround},
        {Set::rightSurroundSide, S::rightSurround},
        {Set::wideLeft, S::leftWide},
        {Set::wideRight, S::rightWide},
        {Set::topFrontLeft, S::topFrontLeft},
        {Set::topFrontRight, S::topFrontRight},
        {Set::topSideLeft, S::topMiddleLeft},
        {Set::topSideRight, S::topMiddleRight},
        {Set::topRearLeft, S::topRearLeft},
        {Set::topRearRight, S::topRearRight},
    };
    for (const auto& [juceType, speaker] : names)
        if (juceType == type)
            return speaker;
    return std::nullopt;
}

/** Pan for a speaker the engine has no name for (left of centre, right of centre...). */
double panOf(ChannelType type)
{
    if (type == Set::leftCentre)
        return -0.5;
    if (type == Set::rightCentre)
        return 0.5;
    return 0.0;
}
} // namespace

juce::File getFolder(const session::Project& project)
{
    const auto file = project.getFile();
    if (file != juce::File())
        return file.getParentDirectory().getChildFile(file.getFileNameWithoutExtension() + " Audio from Video");
    return juce::File::getSpecialLocation(juce::File::userMusicDirectory).getChildFile("The Dojo").getChildFile("Audio from Video");
}

juce::File getFileFor(const session::Project& project, const juce::File& movie)
{
    const auto folder = getFolder(project);
    const auto base = juce::File::createLegalFileName(movie.getFileNameWithoutExtension() + " (audio)");
    auto file = folder.getChildFile(base + ".wav");
    for (int n = 2; file.exists(); ++n)
        file = folder.getChildFile(base + " " + juce::String(n) + ".wav");
    return file;
}

Placement placementOf(const juce::ValueTree& videoClip)
{
    Placement p;
    p.start = session::clip::getStart(videoClip);
    p.offset = session::clip::getOffset(videoClip);
    p.length = session::clip::getLength(videoClip);
    p.after = videoClip.getParent();
    return p;
}

Placement placementFor(const session::Session& session, const EditorState& editor, const juce::File& movie, double start)
{
    juce::ValueTree first;
    for (const auto& t : session.getAllTracks())
        for (const auto& c : t)
            if (c.hasType(session::ids::videoClip) && session::clip::getFile(c) == movie)
            {
                if (editor.isClipSelected(session::clip::getId(c)))
                    return placementOf(c);
                if (!first.isValid())
                    first = c;
            }
    if (first.isValid())
        return placementOf(first);

    Placement p;
    p.start = std::max(0.0, start);
    p.after = session.findTrack(editor.getSelectedTrack());
    return p;
}

juce::String channelLabel(const juce::Array<ChannelType>& speakers, int channel)
{
    if (const auto speaker = speakerOf(speakers, channel))
        return engine::shortName(*speaker);
    const auto type = speakers[channel];
    if (type != Set::unknown && type != Set::discreteChannel0)
        if (const auto name = Set::getAbbreviatedChannelTypeName(type); name.isNotEmpty())
            return name;
    return "Ch " + juce::String(channel + 1);
}

std::vector<juce::ValueTree> place(session::Project& project, EditorState& editor, const juce::File& movie, const juce::File& wav,
                                   const video::SoundInfo& info, const Placement& placement, juce::String& error)
{
    std::vector<juce::ValueTree> created;
    const double fileLength = info.getLengthSeconds();
    const double offset = juce::jlimit(0.0, std::max(0.0, fileLength), placement.offset);
    const double length = placement.length >= 0.0 ? std::min(placement.length, fileLength - offset) : fileLength - offset;
    if (info.numChannels <= 0 || length <= 0.0 || !wav.existsAsFile())
    {
        error = movie.getFileName() + " has no sound to place there.";
        return created;
    }

    auto& session = project.getSession();
    auto* um = &session.getUndoManager();
    project.getAssets().request(wav, {}); // (decoded in the background; the clips play once it is in)
    session.beginTransaction("Import Audio from Video");

    const auto name = movie.getFileNameWithoutExtension();
    session.addWholeFileClip(wav, fileLength, false, placement.start - offset);
    int index = placement.after.isValid() ? session.indexOf(placement.after) + 1 : -1;
    const auto addTrack = [&](const juce::String& trackName, session::TrackFormat format)
    {
        auto t = session.addTrack(session::TrackKind::audio, session.uniqueTrackName(trackName), index);
        if (index >= 0)
            ++index;
        session::track::setFormat(t, format, um);
        created.push_back(t);
        return t;
    };

    if (info.numChannels <= 2)
    {
        // Mono: one mono track. Stereo: one stereo track.
        auto t = addTrack(name, info.numChannels == 1 ? session::TrackFormat::mono : session::TrackFormat::stereo);
        session.addClip(t, wav, placement.start, length, offset);
    }
    else
    {
        // Wider: one mono track per channel, each playing its channel and placed at its speaker.
        const bool rears = hasSides(info.speakers)
                           && (info.speakers.contains(Set::leftSurroundRear) || info.speakers.contains(Set::rightSurroundRear));
        for (int channel = 0; channel < info.numChannels; ++channel)
        {
            auto t = addTrack(name + "." + channelLabel(info.speakers, channel), session::TrackFormat::mono);
            auto c = session.addClip(t, wav, placement.start, length, offset);
            session::clip::setSourceChannel(c, channel, um);
            if (const auto speaker = speakerOf(info.speakers, channel))
            {
                using S = engine::Speaker;
                session::track::setPan(t, static_cast<double>(engine::sideOf(*speaker)), um);
                const double frontRear = *speaker == S::leftRear || *speaker == S::rightRear ? 1.0
                                         : *speaker == S::leftSurround || *speaker == S::rightSurround ? (rears ? 0.0 : 1.0)
                                                                                                    : -1.0;
                session::track::setPanFrontRear(t, frontRear, um);
                session::track::setPanCentre(t, *speaker == S::centre ? 1.0 : 0.0, um);
            }
            else
            {
                session::track::setPan(t, panOf(info.speakers[channel]), um);
            }
        }
    }

    std::set<std::uint32_t> ids;
    for (const auto& t : created)
        ids.insert(session::track::getId(t));
    editor.setSelectedTracks(std::move(ids), session::track::getId(created.front()));
    return created;
}

//==================================================================================================
// Job

Job::Job(session::Project& project, EditorState& editor, std::vector<Item> items, std::function<void(const juce::StringArray&)> onFinished)
    : juce::ThreadWithProgressWindow("Import Audio from Video", true, true)
    , project_(project)
    , editor_(editor)
    , items_(std::move(items))
    , onFinished_(std::move(onFinished))
{
}

Job::~Job()
{
    stopThread(10'000);
}

void Job::start()
{
    // The files are chosen here, on the message thread (each one's name not taken by another).
    done_.clear();
    std::set<juce::File> taken;
    for (const auto& item : items_)
    {
        auto wav = getFileFor(project_, item.movie);
        for (int n = 2; taken.count(wav) > 0; ++n)
            wav = wav.getSiblingFile(wav.getFileNameWithoutExtension() + " " + juce::String(n) + ".wav");
        taken.insert(wav);
        done_.push_back({wav, {}, {}});
    }
    launchThread();
}

void Job::run()
{
    const auto count = static_cast<double>(items_.size());
    for (std::size_t k = 0; k < items_.size() && !threadShouldExit(); ++k)
    {
        setStatusMessage("Decoding the sound of " + items_[k].movie.getFileName() + "...");
        auto& done = done_[k];
        const auto result = video::extractSound(items_[k].movie, done.wav, done.info,
                                                [this, k, count](double p)
                                                {
                                                    setProgress((static_cast<double>(k) + p) / count);
                                                    return !threadShouldExit();
                                                });
        if (result.failed())
            done.error = threadShouldExit() ? juce::String("Cancelled.") : result.getErrorMessage();
    }
}

void Job::threadComplete(bool userPressedCancel)
{
    juce::StringArray problems;
    for (std::size_t k = 0; k < items_.size(); ++k)
    {
        auto& done = done_[k];
        if (done.error.isEmpty() && (userPressedCancel || done.info.lengthInSamples <= 0) && !done.wav.existsAsFile())
            done.error = "Cancelled."; // (never reached: the job stopped before it)
        if (done.error.isNotEmpty())
        {
            if (done.error != "Cancelled.")
                problems.add(items_[k].movie.getFileName() + ": " + done.error);
            continue;
        }
        juce::String error;
        if (place(project_, editor_, items_[k].movie, done.wav, done.info, items_[k].placement, error).empty())
            problems.add(error);
    }
    if (onFinished_)
        onFinished_(problems);
}

} // namespace dojo::ui::videoSound
