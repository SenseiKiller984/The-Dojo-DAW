#pragma once

#include "session/Project.h"
#include "ui/EditorState.h"
#include "video/VideoSound.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <functional>
#include <memory>
#include <vector>

/**
    Importing the sound of a video (File > Import Audio from Video..., a video clip's menu, a movie
    dropped on an audio track, or chosen in Import Audio...).

    The movie's sound is decoded into a WAV file in the project's "<name> Audio from Video" folder (a
    background job: see VideoSoundJob), then placed on new tracks by how many channels it has:
        1 channel     one mono track
        2 channels    one stereo track
        more          one mono track per channel ("Movie.L", "Movie.C", "Movie.LFE", "Movie.Ls"...),
                      each playing its channel of the file and placed at its speaker
    Where the session has a video clip of the movie, the sound lines up with it (same start, offset and
    length: in step with the picture); otherwise it starts at the playhead.
*/
namespace dojo::ui::videoSound
{

/** Where the sound of the session's movies is written. */
[[nodiscard]] juce::File getFolder(const session::Project& project);
/** A file there for `movie`'s sound that does not exist yet ("<movie> (audio).wav", "... 2"). */
[[nodiscard]] juce::File getFileFor(const session::Project& project, const juce::File& movie);

/** Where a movie's sound goes on the timeline. */
struct Placement
{
    double start = 0.0;   ///< timeline seconds
    double offset = 0.0;  ///< seconds into the sound
    double length = -1.0; ///< seconds (< 0: to the end of the sound)
    juce::ValueTree after; ///< the new tracks go below this one (invalid: at the end)
};

/** A video clip of `movie` (the selected one if any, else the first): the sound lines up with it.
    Otherwise `start` and the selected track. */
[[nodiscard]] Placement placementFor(const session::Session& session, const EditorState& editor, const juce::File& movie, double start);
/** In step with `videoClip` (and below its track). */
[[nodiscard]] Placement placementOf(const juce::ValueTree& videoClip);

/** The name of a channel's track (after the movie's name and a dot), from its speaker:
    "L", "R", "C", "LFE", "Ls", "Rs", "Lrs", "Rrs", ... or "Ch 3" where it has none. `speakers` are all
    the movie's (a back pair is a rear pair when there are sides too). */
[[nodiscard]] juce::String channelLabel(const juce::Array<juce::AudioChannelSet::ChannelType>& speakers, int channel);

/**
    Puts a movie's extracted sound (`wav`, as `info` says) on new tracks: one mono track for a mono
    sound, one stereo track for stereo, one mono track per channel for anything wider. One undo step.
    Selects the new tracks and returns them (none, with `error` set, if there is nothing to place).
*/
std::vector<juce::ValueTree> place(session::Project& project, EditorState& editor, const juce::File& movie, const juce::File& wav,
                                   const video::SoundInfo& info, const Placement& placement, juce::String& error);

/**
    Decodes movies' sounds on a background thread (with a progress window and Cancel), then places
    each on the message thread. `onFinished` gets the problems (empty when all went in).
*/
class Job final : private juce::ThreadWithProgressWindow
{
public:
    struct Item
    {
        juce::File movie;
        Placement placement;
    };

    Job(session::Project& project, EditorState& editor, std::vector<Item> items, std::function<void(const juce::StringArray& problems)> onFinished);
    ~Job() override;

    /** Starts it (the window appears if it takes a moment). */
    void start();

private:
    void run() override;
    void threadComplete(bool userPressedCancel) override;

    struct Done
    {
        juce::File wav;
        video::SoundInfo info;
        juce::String error;
    };

    session::Project& project_;
    EditorState& editor_;
    std::vector<Item> items_;
    std::vector<Done> done_;
    std::function<void(const juce::StringArray&)> onFinished_;
};

} // namespace dojo::ui::videoSound
