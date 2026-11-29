#pragma once

#include "engine/EngineController.h"
#include "session/Project.h"
#include "ui/AppServices.h"
#include "ui/BeatMaker.h"
#include "ui/components/ArrangerView.h"
#include "ui/components/BrowserPanel.h"
#include "ui/components/ClipEditor.h"
#include "ui/components/ClipListPanel.h"
#include "ui/components/DevicePanel.h"
#include "ui/components/MixerPanel.h"
#include "ui/EditActions.h"
#include "ui/HeardPosition.h"
#include "ui/components/StatusBar.h"
#include "ui/components/TransportBar.h"
#include "ui/components/VideoWindow.h"
#include "ui/EditorState.h"
#include "ui/VideoSoundImport.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace dojo::ui
{

/**
    Root content component of the main window.

        +-------------------------------------------------------------+
        | TransportBar                                                |
        +-----------+-------------------------------------------------+
        |           | ArrangerView (ruler / track headers / lanes)    |
        | Browser   |                                                 |
        |           +-------------------------------------------------+
        |           | MixerPanel (channel strips ............ master) |
        +-----------+-------------------------------------------------+
        | StatusBar                                                   |
        +-------------------------------------------------------------+

    Also the application's command target: every menu item and keyboard shortcut is an
    ApplicationCommand performed here, and document actions (new / open / save / import / quit with
    an unsaved-changes prompt) live here.

    UI refresh is driven by a juce::VBlankAttachment: once per display refresh the component polls
    the engine's lock-free telemetry and pushes it into the children. The audio thread never calls
    into the UI — the UI pulls.
*/
class MainComponent final : public juce::Component,
                            public juce::ApplicationCommandTarget,
                            public juce::DragAndDropContainer,
                            private juce::ChangeListener
{
public:
    explicit MainComponent(AppServices& services);
    ~MainComponent() override;

    /** Asks to save unsaved changes, then calls `quit` (unless the user cancels). */
    void requestQuit(std::function<void()> quit);

    /** Opens a session file (e.g. given on the command line). */
    void openSessionFile(const juce::File& file);

    /** Replaces the session with the demo project (after asking to save changes). */
    void openDemoProject();

    /** Imports audio files onto new tracks at the playhead (e.g. given on the command line). */
    void importAudioFiles(const juce::StringArray& paths);
    /** Imports the sound of movies (in the background, then onto new tracks): each lines up with a
        video clip of it if there is one, else goes at `seconds`. */
    void importSoundOfVideos(const juce::Array<juce::File>& movies, double seconds);
    void importSoundOfVideos(std::vector<videoSound::Job::Item> items);
    /** Whether the sound of a movie is being decoded now. */
    [[nodiscard]] bool isImportingVideoSound() const noexcept { return videoSoundJob_ != nullptr; }

    enum class BottomTab
    {
        mixer,
        devices,
        editor,
        clips,
    };

    /** Shows one of the bottom panel's tabs. */
    void showBottomTab(BottomTab tab);

    /** What the user was looking at: carried over when the window is rebuilt (new theme). */
    struct ViewState
    {
        ArrangerView::ViewState arranger;
        BottomTab bottomTab = BottomTab::mixer;
        int bottomHeight = 330;
        std::uint32_t selectedTrack = 0;
        std::uint32_t editedClip = 0;
    };
    [[nodiscard]] ViewState getViewState() const;
    /** Call once the component has its size. */
    void setViewState(const ViewState& state);

    /** Beat Maker Mode's keys (ui/BeatMaker.h). */
    [[nodiscard]] BeatMaker& getBeatMaker() noexcept { return *beatMaker_; }
    /** One frame of the display loop now (the VBlank drives it; also for tests, which have no display). */
    void refreshDisplay(double timestampSeconds) { onDisplayRefresh(timestampSeconds); }
    /** Beat Maker is recording into the selected MIDI clip (Record in Beat Maker Mode with one selected). */
    [[nodiscard]] bool isBeatRecording() const noexcept { return beatRecording_; }

    /** Number of UI frames processed so far (used by the start-up smoke test). */
    [[nodiscard]] std::uint64_t getFrameCount() const noexcept { return frameCount_; }

    void paint(juce::Graphics& g) override;
    void resized() override;
    /** The mouse and editing tips (Keyboard tab of the Preferences). */
    void showShortcutHelp();
    [[nodiscard]] ArrangerView& getArranger() noexcept { return arranger_; }
    [[nodiscard]] MixerPanel& getMixer() noexcept { return mixer_; }
    [[nodiscard]] EditorState& getEditorState() noexcept { return editor_; }
    [[nodiscard]] ClipListPanel& getClipList() noexcept { return clipList_; }
    /** Track > Scroll to Track: selects track `number` (1 = first) and brings it to the top of the
        arranger and the left of the mixer. False if there is no such track. */
    bool scrollToTrackNumber(int number);

    /** Keyboard focus starts in the arranger (not in the first text field, e.g. a browser search). */
    void focusGained(FocusChangeType cause) override;

    // juce::ApplicationCommandTarget
    juce::ApplicationCommandTarget* getNextCommandTarget() override { return nullptr; }
    void getAllCommands(juce::Array<juce::CommandID>& commands) override;
    void getCommandInfo(juce::CommandID commandID, juce::ApplicationCommandInfo& result) override;
    bool perform(const InvocationInfo& info) override;

private:
    /** Whether the license allows a command now. */
    static bool isCommandAllowed(juce::CommandID id);
    /** getCommandInfo() before the license's say. */
    void describeCommand(juce::CommandID id, juce::ApplicationCommandInfo& info);
    void onDisplayRefresh(double timestampSeconds);
    void refreshStatusBar();
    void changeListenerCallback(juce::ChangeBroadcaster*) override;

    // Document actions
    void ensureSavedThen(std::function<void()> proceed);
    void save(std::function<void(bool saved)> onDone);
    void saveAs(std::function<void(bool saved)> onDone);
    void showOpenChooser();
    void showImportChooser();
    void showImportVideoChooser();
    void showImportVideoSoundChooser();
    /** Shows (or hides) the Video window. */
    void showVideoWindow(bool show);

public:
    [[nodiscard]] video::FrameServer& getVideoFrames() noexcept { return videoFrames_; }
    [[nodiscard]] VideoWindow* getVideoWindow() noexcept { return videoWindow_.get(); }

private:
    void startNewSession();
    void afterDocumentLoaded();

    // Recording, devices
    void toggleRecording();
    /** Ends a recording (the recorder's, or Beat Maker's) and stops the transport; false if none was running. */
    bool stopRecording();
    /** The transport, menus and status bar show whether anything records. */
    void recordingChanged();

    // Beat Maker Mode (ui/BeatMaker.h)
    /** The selected MIDI clip (the one open in the editor when it is among those selected); invalid if none. */
    [[nodiscard]] juce::ValueTree getSelectedMidiClip() const;
    /** Records the keys into the selected MIDI clip (instead of the recorder): plays and takes what they play. */
    void startBeatRecording();
    void endBeatRecording();
    void createBeatMaker();
    void showNotice(const juce::String& text);
    void addDevice(const deviceActions::DeviceChoice& choice, juce::ValueTree target);
    /** Uses a preset on a track's chain (or the master's): loads it into a device it fits, or adds one. */
    void usePreset(const session::presets::Preset& preset, const juce::ValueTree& target);

    // Dialogs
    void showAudioSettings();
    /** Track menu dialogs. */
    void showNewTracksDialog();
    void showDuplicateTracksDialog();
    void showScrollToTrackDialog();
    /** Clip menu dialogs. */
    void showLoopDialog();
    void showCaptureDialog();
    void showRenameClipDialog();
    void showMessage(const juce::String& title, const juce::String& message);
    /** Playhead to the start; with the preference on, the view follows. */
    void goToStart();
    /** Play / stop. Playing again after a stop at the end of the arrangement starts from the
        beginning (the engine does that); the view follows when "return the view" is on. */
    void togglePlayback();

    AppServices& services_;
    session::Project& project_;
    engine::EngineController& controller_;
    juce::ApplicationCommandManager& commandManager_;
    actions::DuplicateSettings lastDuplicate_; ///< the Duplicate dialog starts from the last choices

    EditorState editor_; // before the components that observe it

    TransportBar transport_;
    BrowserPanel browser_;
    ArrangerView arranger_;
    MixerPanel mixer_;
    DevicePanel devicePanel_;
    ClipEditor clipEditor_;
    ClipListPanel clipList_;
    StatusBar statusBar_;
    HeardPosition heardPosition_;  ///< the playhead shows what is heard (see HeardPosition)
    // The heard playhead of the last frame, and when it was taken (for Beat Maker's timing between frames).
    double heardSeconds_ = 0.0;
    double heardStampMs_ = 0.0;
    bool heardPlaying_ = false;
    std::unique_ptr<BeatMaker> beatMaker_;
    bool beatRecording_ = false;      ///< Beat Maker recording into the selected MIDI clip
    bool beatRecordingPlayed_ = false; ///< the transport has run since it started
    double beatRecordingSinceMs_ = 0.0;
    juce::String notice_;              ///< a message in the status bar until `noticeUntilMs_`
    double noticeUntilMs_ = 0.0;
    int outputLatencySamples_ = 0; ///< the audio device's output latency (refreshed with the status bar)
    /** Shows every control's tooltip (after the mouse rests on it for a moment). */
    juce::TooltipWindow tooltips_{this, 700};

    class Divider;
    std::unique_ptr<Divider> divider_;
    juce::TextButton mixerTab_;
    juce::TextButton devicesTab_;
    juce::TextButton editorTab_;
    juce::TextButton clipsTab_;
    BottomTab bottomTab_ = BottomTab::mixer;
    int bottomHeight_ = 330;

    std::unique_ptr<juce::FileChooser> chooser_;
    std::unique_ptr<videoSound::Job> videoSoundJob_; ///< decoding movies' sound (File > Import Audio from Video...)
    video::FrameServer videoFrames_; ///< decodes video for the arranger's thumbnails and the Video window
    std::unique_ptr<VideoWindow> videoWindow_;
    juce::ScopedMessageBox messageBox_;
    juce::Component::SafePointer<juce::DialogWindow> settingsWindow_;

    double lastFrameTimestamp_ = 0.0;
    double lastStatusRefresh_ = 0.0;
    float loadPeakSinceStatusRefresh_ = 0.0f;
    std::uint64_t frameCount_ = 0;

    juce::VBlankAttachment vblank_; // last: must not fire before the children exist

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(MainComponent)
};

} // namespace dojo::ui
