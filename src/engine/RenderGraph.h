#pragma once

#include "core/HardwareIo.h"
#include "core/TempoMap.h"
#include "core/WarpMap.h"
#include "core/Types.h"
#include "engine/Automation.h"
#include "engine/ChannelLayout.h"

#include <juce_audio_basics/juce_audio_basics.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace juce
{
class AudioProcessorParameter;
}

namespace dojo
{
class ModulationSource;
}

namespace dojo::engine
{

class ProcessorNode;
class ClipStretcher;
class SpatialPanner;
class Decorrelator;
class StreamedAudio;

/** Upper bound on simultaneously rendered tracks. Per-track engine state (buffers, gain smoothing,
    latency-compensation delay lines, meters) lives in fixed arrays of this size so the audio thread
    never allocates. */
inline constexpr int kMaxTracks = 256;

/** Longest plug-in delay compensation per track, in samples (~170 ms at 48 kHz). */
inline constexpr int kMaxCompensationSamples = 8192;

/** A slot's latency-compensation ring when it has more than two channels starts this long (and
    grows, a power of two up to kMaxCompensationSamples, as its delay needs). */
inline constexpr int kMinWideDelaySamples = 1024;

/**
    Room for a slot's signal, allocated on the message thread for a slot that needs more than it has:
    more channels (a multichannel track, or one feeding a multichannel bus or master: its fader
    delivers the destination's channels) or a longer delay compensation ring. Every slot starts with
    two channels and a kMaxCompensationSamples ring. The engine swaps these buffers into the slot when
    it applies the graph that carries them (no allocation on the audio thread); the slot's old
    buffers stay behind in that graph and are freed with it on the message thread. Slots never
    shrink.
*/
struct SlotBuffers
{
    int slot = -1;
    int channels = 2;     ///< main, pre, post, inputScratch, out and the delay ring
    int delaySamples = 0; ///< the delay ring's length
    juce::AudioBuffer<Sample> main, pre, post, inputScratch, delay, out, groupScratch;

    /** Sizes every buffer (cleared) for `blockSize`-sample blocks. Message thread only. */
    void allocate(int numChannels, int ringSamples, int blockSize);
};

enum class TrackKind : std::uint8_t
{
    audio,      ///< plays audio clips (and/or a monitored input) through its device chain
    instrument, ///< MIDI clips (and live MIDI) drive the first device, an instrument
    bus,        ///< sums other tracks (folder children, routed tracks, sends) or an instrument's aux outs
    midi,       ///< MIDI clips (and live MIDI), sent to an instrument track's instrument; no audio
    vca,        ///< VCA Master: its fader, mute and solo control its member tracks; no audio of its own
    masterFader, ///< a last gain stage (fader, mute, post-fader devices) on the main output or a bus
    video,      ///< video clips, shown in the video window; no audio (never in the render graph)
};

enum class MonitorMode : std::uint8_t
{
    off,
    automatic, ///< hear the input while the track is armed
    always,
};

/**
    One audio clip as the audio thread sees it: a window onto decoded (or disk-streamed) sample data,
    placed on the timeline. Times are in seconds, so a graph stays valid across device sample-rate
    changes; the engine converts to samples per block and resamples when the source rate differs.
*/
struct RenderClip
{
    double startSeconds = 0.0;        ///< timeline position of the clip's first sample
    double endSeconds = 0.0;          ///< timeline position just past its last sample
    double sourceOffsetSeconds = 0.0; ///< source time that plays at startSeconds (slip editing)
    double fadeInSeconds = 0.0;
    double fadeOutSeconds = 0.0;
    bool fadeInEqualPower = false;  ///< crossfades use equal-power curves, user fades are linear
    bool fadeOutEqualPower = false;
    double gain = 1.0;
    double loopLength = 0.0;     ///< looped: the first loopLength seconds repeat to the end (0 = not looped)

    double stretch = 1.0;        ///< timeline seconds per source second (2 = half speed)
    std::vector<WarpPoint> warp; ///< warp markers (clip time, source time): the source played through them
    double pitchSemitones = 0.0; ///< independent of stretch
    ClipStretcher* stretcher = nullptr; ///< set when stretch != 1 or pitch != 0

    const float* const* channels = nullptr; ///< in-memory audio (kept alive by RenderGraph::keepAlive)
    const StreamedAudio* streamed = nullptr; ///< or disk-streamed audio
    int numChannels = 0;                    ///< source channels (1 = mono, 2 = stereo, up to 8)
    int sourceChannel = -1;                 ///< play only this source channel (on every output); -1 = all

    /** Which source channel each of the track's channels plays (-1 = none). With numOutputs = 0, the
        stereo default: a mono source (or sourceChannel) on both sides, otherwise channels 0 and 1. */
    int numOutputs = 0;
    std::array<std::int8_t, kMaxChannels> channelMap{};
    SampleCount sourceLength = 0;           ///< frames in the source
    double sourceSampleRate = 48000.0;
};

/** A note relative to its clip's content, in beats (quarter notes). */
struct RenderNote
{
    double startBeat = 0.0;
    double endBeat = 0.0;
    int note = 60;
    float velocity = 0.8f;
    int channel = 1;
    /** Its expression curves (MPE clips): ranges of RenderMidiClip::expression. */
    std::uint32_t pitchFirst = 0, pitchCount = 0;
    std::uint32_t pressureFirst = 0, pressureCount = 0;
    std::uint32_t slideFirst = 0, slideCount = 0;
};

/** A point of a note's expression curve: beats from the note's start; pitch in semitones, pressure
    and slide 0..1. */
struct RenderExpressionPoint
{
    double beat = 0.0;
    float value = 0.0f;
};

/** MPE: the per-note pitch bend range (semitones either way) member channels are sent with. */
inline constexpr double kMpePitchBendRange = 48.0;

/** A continuous controller value at a beat. controller 0..127 = CC; 128 = pitch bend (value 0..1);
    129 = channel pressure (aftertouch). */
struct RenderControl
{
    double beat = 0.0;
    int controller = 1;
    float value = 0.0f; ///< normalised 0..1
    int channel = 1;
};

struct RenderMidiClip
{
    double startSeconds = 0.0;
    double endSeconds = 0.0;
    double contentStartBeat = 0.0; ///< content beat that plays at startSeconds
    double rate = 1.0;             ///< content beats advance `rate` x the tempo (per-track speed)
    double loopLength = 0.0;       ///< looped: the first loopLength seconds repeat (0 = not looped)
    /** Looped: one iteration in timeline beats (the tempo map's), so the loop keeps its length in
        bars through tempo changes. 0: from loopLength at the clip's start tempo. */
    double loopBeats = 0.0;
    std::vector<RenderNote> notes; ///< sorted by startBeat
    std::vector<RenderControl> controls; ///< sorted by beat
    /** MPE (the clip's notes have per-note expression): each note plays on a member channel of its
        own (2..16, assigned by the compiler), its expression sent there as pitch bend (+-48
        semitones), channel pressure and polyphonic aftertouch, and CC 74 (slide). */
    bool mpe = false;
    std::vector<RenderExpressionPoint> expression;
};

/** Automation of one processor parameter. */
struct ParameterLane
{
    juce::AudioProcessorParameter* parameter = nullptr;
    AutomationCurve curve;
    /** How late (in samples) the signal reaching its device is, relative to the timeline (the delay
        of everything before it): the automation is read that much earlier, so it moves with the
        sound it shapes. */
    int latency = 0;
};

/**
    One input's alignment delay into a bus: a send, or an instrument's aux outputs. A ring per channel
    of exactly `length` samples. Made on the message thread; the compiler hands the same line to the
    next graph while the delay is unchanged, so rebuilding the graph does not interrupt the delayed
    signal. Only the receiving bus's render touches it.
*/
struct InputDelayLine
{
    InputDelayLine(int numChannels, int lengthSamples)
        : length(lengthSamples < 1 ? 1 : lengthSamples)
        , rings(static_cast<std::size_t>(numChannels < 1 ? 1 : numChannels), std::vector<Sample>(static_cast<std::size_t>(length), 0.0))
    {
    }

    int length = 1;
    int position = 0;
    std::vector<std::vector<Sample>> rings;
};

/** One device in a chain: its node plus where its sidechain comes from. */
struct RenderDevice
{
    ProcessorNode* node = nullptr;
    int sidechainSource = -1; ///< graph index of the track whose output feeds the sidechain (-1 = none)
    /** On a multichannel signal: linked instances for channel groups 1.. (group 0 is `node`); each
        block they take over `node`'s parameter values and bypass. */
    std::array<ProcessorNode*, kMaxChannelGroups - 1> companions{};
    /** A device with an insert loop (an accessory / effects loop, see InsertLoopHost): the devices
        between its send and its return, in order (empty: it runs in one piece). Stereo tracks only. */
    std::vector<RenderDevice> loop;
    int loopLatency = 0; ///< the loop's devices' latency (a parallel loop's host delays its own signal by it)
};

/** An incoming send, stored on the *receiving* bus (busses pull, so parallel tracks never write to
    shared buffers). */
struct RenderSend
{
    std::uint32_t sendId = 0; ///< the SEND's id (for modulation targets)
    int sourceIndex = -1;
    double gain = 1.0;
    bool preFader = false;
    AutomationCurve gainAutomation; ///< normalised like volume automation; overrides `gain` when set
    /** Delay compensation: a send is taken from its source before the source's own compensation
        delay (pre-fader: before the fader too) and delayed here to the bus's input time, so it lines
        up with everything else the bus receives. */
    int delay = 0;
    InputDelayLine* delayLine = nullptr; ///< (when `delay` > 0)
    /** From the source's (pre- or post-fader) channels to the bus's, when they differ. */
    bool convert = false;
    ChannelMatrix matrix;
    /** A device send: it takes two of a device's extra (aux) outputs on the source track (a console
        channel's bus assignments, aux and cue sends) instead of the track's output; null otherwise.
        It follows the source's mute and solo. */
    const ProcessorNode* auxNode = nullptr;
    int auxLeft = 0, auxRight = 0;
    int auxDevice = -1; ///< (the device's place in the source's chain: its latency up to there)
};

/** A track rendered as an ADM object. */
struct RenderObject
{
    std::uint32_t trackId = 0;
    int trackIndex = 0;   ///< in RenderGraph::tracks
    int slot = 0;
    int numChannels = 1;  ///< 1 (mono) or 2 (stereo: its sides 30 degrees either side of it)
    /** How late the sound at its fader is (samples): the position worked out in a block belongs to
        the timeline that much earlier. */
    int faderLatency = 0;
};

struct RenderTrack
{
    std::uint32_t trackId = 0; ///< stable identity, so smoothing/delay state survives graph swaps
    int slot = 0;              ///< index into the engine's per-track state, buffers and meters
    TrackKind kind = TrackKind::audio;
    bool mono = false; ///< a mono track: its sources are folded to mono before its devices

    /** The channels the track's sources and devices work in: stereo for mono, stereo and instrument
        tracks, one per speaker for multichannel tracks. */
    ChannelLayout layout = ChannelLayout::stereo();
    /** The channels of its destination (the bus it feeds, or the master): the fader converts to these
        (surround panner, or by speaker). */
    ChannelLayout outputLayout = ChannelLayout::stereo();
    /** Channels its slot must have: the most of its own, its destination's, and (a bus) what its
        sends bring in. The engine skips a track whose slot has fewer (the graph's SlotBuffers give
        them). */
    int bufferChannels = 2;
    ChannelGroups groups;       ///< device channel groups of `layout`
    ChannelGroups outputGroups; ///< ... of `outputLayout` (a Master Fader's post-fader devices)
    double panFrontRear = -1.0; ///< surround panner (see surroundPanMatrix)
    double panCentre = 0.0;
    /** The 3D panner (a mono or stereo track into a multichannel destination): VBAP gains from
        `spatialPanner` (for outputLayout) for its position, the diffuse part (size) through
        `decorrelator` (one filter per output channel, this track's own, kept across graphs). */
    bool pan3d = false;
    double azimuth = 0.0;   ///< degrees, -180..180, positive to the left
    double elevation = 0.0; ///< degrees, -90..90
    double distance = 1.0;  ///< 0 (at the listener) .. 1 (at the speakers)
    double size = 0.0;      ///< 0 (a point) .. 1 (all around, diffuse)
    AutomationCurve azimuthAutomation, elevationAutomation, distanceAutomation, sizeAutomation; ///< normalised lanes
    const SpatialPanner* spatialPanner = nullptr;
    Decorrelator* decorrelator = nullptr;
    /** Rendered as an ADM object (a 3D-panned track, when the graph keeps objects apart): its fader
        delivers its own channels (one for a mono track, two for stereo), not panned, and nothing
        sums it into its destination. Its position is still worked out (and published) each block. */
    bool object = false;
    /** Needs a wide slot (layout or outputLayout has more than two channels). */
    [[nodiscard]] bool isWide() const noexcept { return layout.isMultichannel() || outputLayout.isMultichannel(); }

    // Mix
    double volume = 1.0; ///< linear; ignored while volumeAutomation has points
    double pan = 0.0;    ///< -1..1; ignored while panAutomation has points
    bool audible = true; ///< mute/solo resolved
    bool phaseInverted = false;
    AutomationCurve volumeAutomation; ///< normalised 0..1 = -60 dB .. +6 dB (see automationToGain)
    AutomationCurve panAutomation;    ///< normalised 0..1 = left .. right
    std::vector<ParameterLane> parameterLanes;

    // Sources
    std::vector<RenderClip> clips;         ///< audio tracks; sorted by start
    std::vector<RenderMidiClip> midiClips; ///< instrument tracks; sorted by start
    std::vector<int> busSources;           ///< bus tracks: graph indices whose main output feeds this bus
    std::vector<RenderSend> sends;         ///< bus tracks: incoming sends
    int auxSourceIndex = -1;               ///< bus fed from an instrument's aux outputs (multi-out)
    int auxChannel = 0;                    ///< first aux channel (a stereo pair)
    ChannelMatrix auxMatrix;               ///< the stereo pair into a multichannel bus
    int auxDelay = 0;                      ///< ...delayed to this bus's input time (see RenderSend::delay)
    InputDelayLine* auxDelayLine = nullptr;

    // Inputs
    int inputChannel = -1; ///< first device input channel, -1 = none
    bool inputStereo = true;
    int inputCount = 0; ///< multichannel tracks: consecutive input channels (one per layout channel)
    MonitorMode monitor = MonitorMode::automatic;
    bool armed = false;
    bool receivesLiveMidi = false;

    // Processing
    std::vector<RenderDevice> devices; ///< on instrument tracks: its MIDI effects, the instrument, its audio effects
    int instrumentIndex = -1;          ///< which device is the instrument (-1: none)
    bool needsPreFaderCopy = false;    ///< some bus pulls a pre-fader send from this track
    /** Some bus pulls a post-fader send from this track, and the track has a compensation delay: the
        send is taken before that delay (the bus delays it to its own input time). */
    bool needsPostFaderCopy = false;

    // Routing
    int outputIndex = -1;           ///< graph index of the bus this track feeds; -1 = master; -2 = none
    int compensationDelay = 0;      ///< plug-in delay compensation applied to the post-fader output
    /** How late (samples, relative to the timeline) the signal is where it enters this track (a bus:
        its latest input), and at its fader (after its devices). Automation of the fader, pan, VCAs,
        a Master Fader and incoming sends is read that much earlier, so it moves with the sound. */
    int inputLatency = 0;
    int faderLatency = 0;

    /** Instrument tracks: the MIDI tracks (graph indices) whose MIDI their instrument also plays. */
    std::vector<int> midiSources;

    /** VCA Masters this track belongs to (directly or through nested VCAs): each multiplies its
        volume by its gain, or by its automation when that has points. */
    struct VcaGain
    {
        double gain = 1.0;
        AutomationCurve automation; ///< normalised like volume automation
    };
    std::vector<VcaGain> vcaGains;

    /** A Master Fader on this bus: one more fader (with mute) and post-fader devices on its output. */
    bool hasPostFader = false;
    double postVolume = 1.0;
    bool postAudible = true;
    AutomationCurve postVolumeAutomation;
    std::vector<RenderDevice> postDevices;
};

/** Up to this many of a bus's incoming sends can be modulated. */
inline constexpr int kMaxModulatedSends = 16;

/** One target of a modulator (an LFO device), resolved by the compiler. */
struct ModulationTarget
{
    enum class Kind : std::uint8_t
    {
        parameter,    ///< a device or plug-in parameter (normalised value)
        volume,       ///< a track's fader (normalised like volume automation)
        pan,          ///< a track's pan (0 = left .. 1 = right)
        send,         ///< a send level (normalised like volume automation)
        masterVolume, ///< the master fader
        azimuth,      ///< the 3D panner (normalised like their automation lanes)
        elevation,
        distance,
        size,
    };

    Kind kind = Kind::parameter;
    juce::AudioProcessorParameter* parameter = nullptr;
    int slot = -1;      ///< volume / pan: the track's slot; send: the receiving bus's slot
    int sendIndex = -1; ///< send: index into that bus's sends
    double minimum = 0.0, maximum = 1.0; ///< the range the modulator sweeps (normalised)
    double base = 0.5;  ///< the parameter's value before it was mapped (restored while bypassed)
};

/** A modulator: its device (for the bypass state), the value source, and what it moves. */
struct RenderModulator
{
    ProcessorNode* node = nullptr;
    ModulationSource* source = nullptr;
    std::vector<ModulationTarget> targets;
};

/**
    An immutable snapshot of everything the audio thread renders.

    Built on the message thread whenever the session changes, handed to the audio thread by pointer
    (command::SwapGraph) and never modified afterwards. The graph it replaces is returned through a
    lock-free queue and destroyed on the message thread, so the audio thread never frees memory.

    `tracks` is in dependency order and grouped into `levels`: every track in a level depends only on
    tracks in earlier levels, so the tracks of one level are rendered in parallel.
*/
struct RenderGraph
{
    std::uint64_t serial = 0; ///< assigned by EngineController; echoed back via telemetry
    double tempo = 120.0;     ///< the start tempo
    /** The timeline's tempo and time signatures (never null; immutable, shared with the session). */
    std::shared_ptr<const time::TempoMap> tempoMap = std::make_shared<const time::TempoMap>();
    double speed = 1.0; ///< global varispeed (timeline seconds per real second)
    bool loopEnabled = false;
    double loopStart = 0.0;
    double loopEnd = 0.0;
    bool hasTransportSettings = false; ///< apply speed/loop from this graph when it is swapped in
    double arrangementEnd = 0.0;       ///< end of the last clip (for "stop at the end"); 0 = no clips
    // Recording: what armed audio tracks with automatic monitoring hear.
    bool inputOnlyMonitoring = false; ///< always their input; otherwise Auto Input (tape-style)
    double punchStart = 0.0;          ///< while recording, the input is heard from here...
    double punchEnd = 1.0e300;        ///< ...to here (the track's clips before and after)

    double masterGain = 1.0;
    /** The master's channels (stereo, or a surround format), its device channel groups, and how it
        is folded down to stereo for an audio device with fewer outputs. */
    ChannelLayout masterLayout = ChannelLayout::stereo();
    ChannelGroups masterGroups;
    ChannelMatrix masterFoldDown;
    /** A mono master: it mixes in stereo (masterLayout), summed to one channel where the tracks
        arrive (before its devices) and again before it is heard or written - both speakers get the
        same signal, an export one channel. */
    bool masterMono = false;
    AutomationCurve masterVolumeAutomation;
    std::vector<RenderDevice> masterDevices;
    std::vector<ParameterLane> masterParameterLanes;
    /** A Master Fader on the main output: after the master bus, one more fader (with mute) and its
        post-fader devices. */
    bool hasMasterFader = false;
    double masterFaderVolume = 1.0;
    bool masterFaderAudible = true;
    AutomationCurve masterFaderAutomation;
    std::vector<RenderDevice> masterFaderDevices;
    std::vector<ParameterLane> masterFaderParameterLanes;

    std::vector<RenderTrack> tracks;
    std::vector<std::vector<int>> levels; ///< graph indices per dependency level
    /** LFO devices and their targets: applied once per block, before any track renders. */
    std::vector<RenderModulator> modulators;
    std::vector<int> masterSources;       ///< graph indices feeding the master bus
    /** The tracks rendered as ADM objects (RenderTrack::object), in the session's order. Each one's
        slot output holds its channels, aligned with the master output (like the bed). */
    std::vector<RenderObject> objects;
    /** The objects also play on the device's outputs, after the bed's channels (for an external
        renderer); the bed then plays as it is, one output per channel. */
    bool objectOutputs = false;
    /** Devices in the graph that send to the sound card's outputs and return from its inputs (HW
        Inserts): before each sub-block the engine gives them the sound card's inputs, after it adds
        their sends to the outputs. */
    std::vector<HardwareIoDevice*> hardwareIo;

    int totalLatency = 0; ///< latency of the whole graph at the master output (for offline renders)
    int masterInputLatency = 0;  ///< where every path meets at the master's input
    int masterVolumeLatency = 0; ///< after the master's devices (its fader and a main Master Fader)

    std::vector<std::shared_ptr<const void>> keepAlive; ///< owners of sample data, nodes, stretchers

    /** Room the engine swaps into slots before it runs this graph (see SlotBuffers). Afterwards it
        holds those slots' old buffers, freed with the graph. */
    std::vector<SlotBuffers> slotBuffers;
};

/** Volume automation mapping, linear in dB: 0 -> -inf (silence), (0, 1] -> -60 dB .. +6 dB, so 0 dB
    sits at 60/66 ≈ 0.909. */
[[nodiscard]] double automationToGain(double normalised) noexcept;
[[nodiscard]] double gainToAutomation(double linearGain) noexcept;

/** Balance pan law: centre is unity on both sides; panning attenuates the opposite side linearly. */
[[nodiscard]] inline std::pair<double, double> balancePanGains(double pan) noexcept
{
    pan = pan < -1.0 ? -1.0 : (pan > 1.0 ? 1.0 : pan);
    return {pan <= 0.0 ? 1.0 : 1.0 - pan, pan >= 0.0 ? 1.0 : 1.0 + pan};
}

} // namespace dojo::engine
