# The Dojo: architecture

This document describes how The Dojo is built: the layers, the threads, the real-time rules, the signal path and the document model.

## 1. Stack

| Concern | Choice | Why |
|---|---|---|
| Language | **C++20** | Deterministic, GC-free execution with direct control over memory and threads. It is the native language of every plug-in SDK (VST3, CLAP) and audio driver API (ASIO, WASAPI, ALSA, JACK). |
| Build | **CMake ≥ 3.22 + Ninja / Visual Studio**, `CMakePresets.json`, `FetchContent` | One build description for both OSes. Dependencies are pinned and fetched automatically, and presets give reproducible configurations for local builds and CI. |
| Audio I/O, MIDI, plug-in hosting, file formats, DSP | **JUCE 9.0.4** (`juce_audio_*`, `juce_dsp`) | A single API over ASIO / WASAPI / DirectSound and ALSA / JACK, plus hot-pluggable MIDI device I/O, VST3 hosting, WAV/FLAC/MP3 codecs and SIMD DSP building blocks. It's the industry-standard framework, with a decade of production use in commercial DAWs and plug-ins. |
| GUI | **JUCE `juce_gui_basics`**, custom look-and-feel | It draws every pixel itself, so the UI is identical on Windows (Direct2D) and Linux (X11). Fonts are embedded and the window chrome is drawn by JUCE, so even text metrics and title bars match. |
| CLAP hosting | Our own `juce::AudioPluginFormat` on the official `free-audio/clap` SDK (MIT, headers only) | JUCE hosts VST3 natively; CLAP plug-ins go through the same `AudioPluginFormatManager` / `AudioPluginInstance` interfaces, so the rest of The Dojo treats both alike. |
| ARA 2 hosting | JUCE's ARA host model (`JUCE_PLUGINHOST_ARA`, `juce::ARAHostModel`) on Celemony's ARA SDK 2.3.0 (Apache 2.0), `DOJO_WITH_ARA` | Melodyne, VocAlign and the like edit the audio itself, so they need the clips and their audio, not just a stream; ARA is how they get them, on both OSes (VST3). JUCE 9 builds the host dispatch and gives typed wrappers over the C API. |
| Time-stretch / pitch-shift | Signalsmith Stretch (MIT, headers only) | High-quality, allocation-free processing after configuration; supports seeking, which clip playback needs after every locate. |
| MP3 encoding | LAME 3.100 (LGPL), vendored | JUCE reads MP3 but does not write it. |
| Tests | Catch2 v3 | The suite exercises the real engine headless, with the allocation trap armed. |

**Rejected alternatives.** Rust has excellent safety properties, but its plug-in *hosting* and GUI ecosystems (VST3/CLAP hosts, ASIO, a production-grade cross-platform widget toolkit) are still immature for a full DAW. Garbage-collected runtimes (C#, Java, Go, JS) are excluded by the real-time rules.

## 2. Source layout and layering

```
src/
  core/     pure C++20, no JUCE: lock-free SPSC queue, RT guards + allocation trap,
            musical-time maths, TempoMap (tempo changes, linear and curved ramps, time signatures;
            immutable, read by the audio thread), shared types, generated Version.h, HardwareIo
            (devices that use the sound card's channels themselves), WarpMap (clip time <-> source time)
  licensing/ license keys: Crypto (Monocypher's Ed25519 and BLAKE2b), LicenseKey (the DOJO1 format),
            PublicKey (the embedded public key, revocations), Features (what each license allows;
            gate, the switch the rest asks), DemoLedger (the free trial's sealed record, kept in
            several places), LicenseManager, CaptureGuard (recording programs, virtual devices)
  engine/   AudioEngine (real-time state, process(), offline render), WorkerPool, RenderGraph,
            command/telemetry protocol, ProcessorNode (runs any juce::AudioProcessor in the 64-bit
            path), Automation (monotone splines), RealtimeHandoff (ReleasePool, LiveMidiQueue,
            CaptureStream, DiskWriterThread), TrackTaps (watched tracks' sound for displays),
            EngineController (the UI's facade),
            io/ (AudioDeviceHost: driver + MIDI binding, LameMp3Format),
            Preview (browser file preview: decoder thread + PreviewPlayer on the audio thread),
            dsp/ (clip renderer, ClipStretcher, StreamedAudio, test tone)
  devices/  native devices as juce::AudioProcessors: EQ, Compressor, Limiter, Reverb, Delay, Echo,
            Utility, AmpCabinet, PitchShifter; instruments WavetableSynth, Operator, Sampler,
            DrumRack, Impulse; MIDI effects (MidiEffects: Arpeggiator, Chord Generator, Scale,
            MIDI Filter); HardwareInsert (outboard gear through the sound card, ping calibration);
            CvDevices (CV/Gate to modular synths through DC-coupled outputs: CV Instrument with
            calibration, CV Triggers, CV Clock, CV Utility; CV In as a modulation source);
            dsp/ (biquads, SynthCore: envelopes, ZDF filters, LFOs,
            band-limited mipmapped wavetables); SampleSlot (RT-safe sample hand-over); DrumKits
            (the built-in drum machines' samples: unpacked on demand, "kit:" references); registry
  plugins/  ClapPluginFormat (CLAP host), PluginManager (formats, known list, out-of-process scan)
  scanner/  dojo-plugin-scanner: opens one plug-in file and reports what it contains
  video/    VideoSource decoders (built-in Motion-JPEG AVI, FFmpeg, Media Foundation), FrameServer
            (background decoding for the Video window and thumbnails), VideoMux (a movie's picture
            copied with a new sound: built-in AVI, FfmpegMux, MediaFoundationMux)
  session/  the document: Session (juce::ValueTree + UndoManager; Takes.cpp: take lanes and
            comping), AudioAssetCache (decoding, peaks, disk streaming service), DeviceManager (live
            device instances), GraphCompiler (session -> RenderGraph), Recorder (takes, loop
            recording), Exporter, AraHost (the ARA documents ARA plug-ins see), AudioEdits (pitch
            and spectral edits of clips: background analysis and renders), audioedit/ (Stft,
            PitchAnalysis: YIN and multi-f0 notes, PitchRender: the peak-shifting vocoder,
            Spectral: region operations, de-noise, de-hum, spectrograms), Presets (device presets,
            chains and drum kits), DrumKitDemo (a kit's demo beat rendered by a Drum Rack), Project
            (file I/O)
  ui/       look-and-feel and themes (theme/: a palette the active theme writes; switching rebuilds
            the main component, keeping the view), Preferences + PreferencesWindow,
            MainComponent (commands, menus, document actions), BeatMaker (Beat Maker Mode's
            keys), arranger, mixer,
            devices panel + device editors (hardware replicas draw their machine with
            HardwarePainting: meters, lamps, wood, leather, faders; consoles set a
            ConsoleLookAndFeel on their editor; SpectrumAnalysis: the EQ's spectra and masking),
            surfaces/ (Mackie Control and HUI protocols, ControlSurfaces, DevicePorts),
            clip editor (piano roll, step sequencer, score/ (Notation: MIDI to engraved notation;
            MusicXml; ScoreView), PitchEditor, SpectralEditor, inspector),
            browser (devices/plug-ins and user folders, search, preview; BrowserDrag carries file
            paths to any drop target), transport, export dialog, EditorState (selection, grid, clipboard)
  app/      JUCEApplication (UI-thread entry), MainWindow, settings, CLI options, smoke test
resources/  embedded fonts (OFL), built-in presets and drum kits, the drum machines' sample archives
            (kits/ compiled in, drum-machines/ copied beside the application)
tools/      drumkits/make_kits.py, roland.py and akai.py (build the kits and archives from the original sample
            sets: names, playable kits, selector kits so that every sample is on a pad)
tests/      Catch2 suite (plus a real CLAP binary and a real ARA VST3, DojoTestAra, built for the
            hosting tests)
third_party/lame  vendored MP3 encoder
cmake/      options, compiler policy, pinned dependencies
```

Each layer may depend only on the layers above it in this list (devices and plugins sit beside each other, below the engine). The UI never touches `AudioEngine` directly except for read-only status; it goes through `EngineController`.

JUCE's modules are compiled **once** into the `dojo::juce` static library, and the app, engine and tests all link that library.

## 3. Threads

```mermaid
flowchart LR
    subgraph UI["Message thread (UI)"]
        MC[MainComponent<br/>VBlank refresh] --> EC[EngineController]
    end
    subgraph RT["Audio thread (driver callback)"]
        CB[AudioDeviceHost::EngineCallback] --> AE[AudioEngine::process]
    end
    EC -- "EngineCommand<br/>lock-free SPSC queue" --> AE
    AE -- "EngineTelemetry<br/>lock-free atomics" --> MC
```

| Thread | Entry point | Owner |
|---|---|---|
| Message / UI | `DojoApplication::initialise()` (via `START_JUCE_APPLICATION`) | JUCE |
| Audio | `AudioDeviceHost::EngineCallback::audioDeviceIOCallbackWithContext()` → `AudioEngine::process()` | The audio driver (ASIO / WASAPI / ALSA / JACK). JUCE raises it to real-time priority (MMCSS "Pro Audio" on Windows, `SCHED_FIFO` on Linux when permitted). |
| Engine workers | `WorkerPool`: up to 7 real-time threads (CPU count − 1) | Engine. Each block, the tracks of one dependency level are claimed by the audio thread and the workers through one atomic job word (CAS); workers are woken by a semaphore and the audio thread joins by spinning. Workers run inside `ScopedRealtimeSection` like the audio thread. |
| MIDI input | Driver threads | `AudioDeviceHost`'s MIDI callback pushes into `LiveMidiQueue` (producer side serialised by a mutex the audio thread never touches). |
| Audio decoding (2 threads) | `AudioAssetCache` job pool | Session. Decodes imported files and computes waveform peaks off the UI thread. |
| Disk streaming | `AudioAssetCache::StreamService` | Session. Keeps the chunks of long files around what is being played resident (read-ahead), evicts the rest; freed only after the engine has completed two more blocks. |
| Disk writing | `DiskWriterThread` | Recorder / real-time exports. Drains lock-free capture streams to WAV/FLAC/MP3 files. |
| Offline export | `Exporter` thread | Session. Owns the engine while live processing is paused, renders faster than real time. |
| Plug-in scanning | `PluginManager` thread + one `dojo-plugin-scanner` child process per file | A plug-in that crashes or hangs while being scanned only kills the child and gets blacklisted. |
| Browser search | `BrowserPanel::SearchThread` | UI. Searches the added folders recursively; results are posted back to the message thread. |
| Audio edits (2 threads) | `AudioEdits` job pool | Session. Pitch analysis, spectral and pitch renders of edited clips and spectrograms. Jobs read a clip's decoded source region (shared, immutable) and post their results back to the message thread, which writes them into the session; a render is written to a new file and loaded before the clip plays it. Cancelled by newer edits (a flag the jobs poll). |
| Preview decoding | `PreviewService` thread | Engine. Decodes and resamples a previewed file into a buffer allocated up front, publishing how far it got (`framesReady`, release/acquire) so playback starts before decoding ends. Audio made for previewing (a drum kit's demo beat) is handed over whole, resampled on the message thread if needed. The audio thread adds the sound to the device output after the mix (never metered, recorded or exported); sounds are handed over and retired like `SampleSlot`. |

## 4. Real-time rules and how they are enforced

Code reachable from `AudioEngine::process()` must never:

* allocate or free heap memory,
* take a lock, wait on a condition, sleep or do I/O,
* call into the UI, log, or throw.

How the rules are enforced:

| Mechanism | What it does |
|---|---|
| `dojo::rt::ScopedRealtimeSection` + allocation trap (`src/core/rt/AllocationTrap.cpp`) | Replaces global `operator new`/`delete`. Any heap traffic on a thread inside a real-time section is counted. The count is shown in the status bar of non-Release builds, and the suite asserts it stays at zero across ~10 s of randomised rendering. ASan/TSan builds omit the trap, because their runtimes own the allocator. |
| `rt::SpscQueue<T>` | Bounded, wait-free, cache-line-padded ring buffer. `T` must be trivially copyable, so copying an element can't allocate, lock or throw. Its memory ordering is verified by a 2-million-element cross-thread test under ThreadSanitizer (`linux-tsan` preset). |
| `EngineCommand` is a `std::variant` of trivially-copyable structs | A `static_assert` keeps it that way. |
| `rt::ThreadOwnershipChecker` | Asserts that the single-producer queue is only fed from one thread. |
| `juce::ScopedNoDenormals` | FTZ/DAZ for the duration of the callback. |
| Sub-block rendering | Drivers that over-deliver frames can never overrun pre-allocated buffers. |
| `--smoke-test` in CI | Launches the real app on both OSes and fails on any RT violation. |
| Hand-over patterns | `RenderGraph` swap with a return queue; `ReleasePool` (epoch-deferred frees); `SampleSlot` (acknowledged pointer swap for instrument samples); `CaptureStream` (wait-free ring, polled by a disk thread, no wake-up syscall); offline render hand-over (sequentially consistent flags, no waiting on the audio thread). |

**One caveat, stated plainly.** JUCE's driver layer (and essentially every driver abstraction, PortAudio and RtAudio included) brackets each callback with a mutex. That mutex is only ever contended while a device starts or stops, and no audio is being rendered then. In steady state it is an uncontended user-space atomic: no syscall, no blocking. The Dojo's own code takes no locks on the audio thread at all.

## 5. UI → audio: commands

```
UI widget -> EngineController::play()/setMasterGainDecibels()/...
          -> EngineCommand (trivially copyable)
          -> AudioEngine::post()  [wait-free push]
          -> drained at the start of the next audio block
```

The queue is bounded, so pushes can fail. The only realistic case is when no device is running and nothing drains the queue. In that case `EngineController` parks commands in a message-thread outbox and retries them in FIFO order on a timer. Consecutive *coalescable* commands are merged there. These are absolute setters such as gain, where only the newest value matters. Nothing is silently dropped.

**Large objects: the render graph.** What the audio thread plays is an immutable `RenderGraph`: tracks in dependency order and grouped into *levels*, with their kind (audio / instrument / bus), mix settings and automation curves, clips (pointers into decoded or streamed audio, plus clip stretchers), MIDI clips, device chains (`ProcessorNode`s), bus sources, sends, aux returns, sidechains and compensation delays. Everything it points to is kept alive by `shared_ptr`s owned by the graph.

1. **Build.** Every session edit, coalesced per message-loop iteration, makes `GraphCompiler` build a fresh graph on the message thread.
2. **Hand over.** `EngineController::publishGraph()` posts it to the audio thread by pointer (`command::SwapGraph`), with at most one graph in flight; newer graphs replace the pending one.
3. **Swap and return.** The audio thread swaps the pointer and pushes the old graph onto a lock-free *return queue*.
4. **Destroy.** `EngineController` destroys returned graphs on its housekeeping timer.

So the audio thread never allocates or frees, even though the document changes freely. Per-track state that must outlive a swap (gain smoothing, meters) lives in fixed engine arrays indexed by a stable *slot* that the compiler assigns to each track. The test suite asserts zero heap activity on the audio thread while graphs are swapped during playback.

**Sample-rate independence.** Clip positions are in seconds. The engine converts them per block and resamples sources whose rate differs from the device's (4-point Hermite). Changing the device rate therefore needs no rebuild, and the playhead keeps its time position across rate changes.

## 6. Audio → UI: telemetry

Continuous status (peak levels, DSP load, playhead, transport state) is published through individual lock-free atomics in `EngineTelemetry`. A queue would be the wrong tool here: only the latest value matters.

Peak values are "max since last read". The audio thread raises them with a CAS max and the UI collects and resets them with `exchange(0)` once per frame, so a one-sample transient can't fall between two UI frames.

The UI **pulls** telemetry from a `juce::VBlankAttachment` callback once per display refresh. The audio thread never calls into the UI.

**Control surfaces.** `ui::surfaces` keeps the protocols apart from the session. `SurfaceProtocol` holds pure encoders and decoders for Mackie Control (stateless: pitch-bend faders, note keys, relative CCs, SysEx LCD and handshake) and HUI (a stateful decoder: a zone, then its port; a fader's high bits, then its low ones). `ControlSurfaces` (owned by the main window, so it outlives theme rebuilds of the main component) maps their events onto the session, the selection and the application's commands through a `Host` of callbacks. Thirty times a second it sends each unit only what changed since the last update (faders, LEDs, rings, LCD lines, meters, displays); a touched fader is never driven. MIDI reaches it through `Ports`. In the application, `AudioDeviceHost::routeMidiInput` diverts a surface's input, SysEx included, from the engine's live MIDI to a handler that queues it under a mutex. That is on a MIDI thread, never the audio thread, and the timer drains the queue on the message thread. Removing a route takes the same mutex, so no call is still running once it returns. Meters read `EngineTelemetry::surfacePeaks`, a second max-since-read accumulator per track, so the surfaces never steal the mixer's peaks.

**Track taps.** Displays that need a track's sound rather than a number (the EQ's spectrum overlays) watch it in `engine::TrackTaps`: 16 taps, each a track id and a ring of 8192 atomic floats with a write index. `watch()` and `unwatch()` are counted, so several EQs can follow one track; they run on the message thread, and claiming a tap publishes its id last with release order. The audio thread writes each watched track's post-fader output, summed to mono, after its fader and phase (`AudioEngine::processTrack`). When no tap is in use that is one atomic load per track; otherwise it is a compare per tap. The UI copies the newest samples at its own pace and runs the FFT itself (`ui::spectrum::Analyser`). Nothing is allocated or locked on the audio thread. The EQ's sidechain input is the other way to get a track's sound: the compiler routes the picked track to the device's second input bus, and the EQ keeps that bus's mono sum in its own analyser ring.

## 7. Signal path and precision

The internal mix runs in `double` (`dojo::Sample`). Conversion to and from the driver's `float` happens once, at the device edge. Devices that support 64-bit processing (all native devices) run in place; 32-bit plug-ins go through a pre-allocated scratch buffer.

```
for each dependency level (in parallel across the worker pool):
    source:  audio clips (resampled / time-stretched / streamed, faded, crossfaded) + monitored input
           | MIDI clips + live MIDI -> instrument
           | bus: sum of routed tracks, folder children, sends, an instrument's aux outputs
    -> device chain (sidechains from earlier levels) -> pre-fader copy (for pre-fader sends)
    -> smoothed volume / pan (automation), mute/solo, phase -> meter -> delay compensation
master: sum of tracks routed to it -> master devices -> master gain (automation) -> meter -> out
device out += browser preview (live callbacks only)
```

- **Insert loops.** A device whose processor implements `InsertLoopHost` (the Rhodes Suitcase) can hold devices of its own (DEVICE children of its DEVICE). When its loop is engaged and not empty, the compiler gives its `RenderDevice` a nested `loop` chain, and the engine runs the host in two halves around it: `processSend()` (up to the send; the buffer then holds the send), the loop's devices in order, then `processReturn()` (from the return to the output). A disengaged loop or a bypassed host runs the device in one piece. A loop can be in series (everything passes through it) or in parallel (the TG12345's echo send: the host mixes the return with its own signal, which it delays by the loop's latency, `RenderDevice::loopLatency`, passed to `processReturn()`). Loop devices count in their track's latency, automation lanes, sidechain dependencies and delay compensation; the loop switch reports a latency change, so the graph is recompiled when it flips.
- **MIDI effects.** A track's MIDI (its clips, live input, MIDI tracks playing it) is one buffer that runs through the device chain with the audio. Processors that accept MIDI get it and may rewrite it in place; the rest get an empty one. MIDI effects (`devices::MidiEffect`: Arpeggiator, Chord Generator, Scale, MIDI Filter) pass the audio through and rewrite the MIDI, so they sit before the instrument. `ProcessorNode::isInstrument()` excludes them, and the compiler records which device is the instrument (`RenderTrack::instrumentIndex`) for its aux outputs and their tap time. On a MIDI track the chain's MIDI is what its instrument track picks up. The UI keeps every chain in the order MIDI effects, instrument, audio effects (`deviceActions::canMoveDevice`, `insertionIndex`). MIDI effects write raw bytes into a pre-sized buffer and never allocate.
- **Warp markers.** A clip's warp map (`core/WarpMap.h`, pure and allocation-free) runs from its start (clip time 0 plays its source offset) through its markers (clip time, source time; both increasing) and continues past the last marker at the clip's stretch. Markers are stored on the CLIP tree relative to the clip's start, so moving one changes only the two stretches beside it. Trims, splits and Render Clip Gain shift or cut them so every moment of the source keeps its place. The compiler copies them into `RenderClip::warp` (scaled by the track's speed) and gives a warped clip the stretcher. `ClipStretcher` takes its source position from the map and seeks at the map's local rate, so it feeds varying amounts of source per block; Signalsmith Stretch follows the changing ratio. Segments are capped at 4x the source's speed, which keeps the stretcher's pre-sized input buffer large enough. Hitpoints come from the tempo detector's onset stages (`tempo::detectHitpoints`), run over the part of the file a clip plays, and are stored on the clip as source seconds.
- **Take lanes and comping.** A track's TAKELANE children hold takes: clips that never play. The track's own clips are the comp, so playback, export and editing need nothing new. Comp clips carry the id of the lane they came from (`take`), which drives the lanes' highlights. `Session::compTake` (session/Takes.cpp) swipes a stretch of a lane into the comp in three steps.
  - It first joins neighbouring comp clips that are untouched copies of the same take (same file and source timing, gain, no locks), so the take is cut again as one clip and their outer edits stay put. Repeated swipes therefore never drift.
  - It then plans each edit against the comp clip across it: a crossfade of the set length centred where both sides have material. The new piece is cut from the take with `splitClip`, so stretched, warped, looped and MIDI takes all cut correctly.
  - Overlapping clips get equal-power crossfades from the compiler (`applyCrossfades`). Where the same material goes on, the clips get linear fades of exactly the overlap, which the compiler keeps, so the crossfade is equal gain. Leftovers inside an earlier crossfade are removed.
  - A track's `audition` names a lane the compiler plays instead of the comp.
  - The Recorder puts takes in lanes when a take covers earlier material, the track has lanes, or a loop recording has several passes; loose comp material first goes into a lane of its own (`keepCompInTakeLane`).
  - Loop recording leaves the engine's loop running during the capture (`CaptureSession::suspendLoop` false). The engine counts the wraps (`loopPasses`) and stamps captured MIDI with them. The audio stays one continuous file: each pass is a window onto it at `firstWrap + (k - 1) * loop + latency`.
- **Hardware inserts.** A device implementing `HardwareIoDevice` (core/HardwareIo.h: the HW Insert) uses the sound card's channels itself. The node detects it (`ProcessorNode::getHardwareIo()`), and the compiler lists every such device in the graph (`RenderGraph::hardwareIo`, a chain's own instance only, never a surround companion). Before each sub-block's levels run, the engine hands each one the sound card's inputs for that sub-block (`HardwarePorts`: 64-bit `inputBus_` pointers, channel counts, buffer size, the driver's reported latency; `live` is false in offline renders). The device reads its return from them while it processes and keeps its send in a buffer of its own. After the master is written to the outputs, the engine has each one add its send to the sound card's outputs (`addSends`), so devices on parallel workers never write to shared memory. The ports hold for one sub-block only, so a device processed without them (an offline render, a companion) passes its signal through, delayed by its latency. The round trip is the device's latency, and delay compensation does the rest. The device measures it on the audio thread by sending a sweep and recording the return, and analyses it on the message thread in `service()` (called by the DeviceManager's timer under its lock, so never while devices are re-prepared). `AudioDeviceHost` passes the driver's input and output latency to the engine (`setDeviceLatency`) as the figure used until a measurement exists.
- **Device sends.** A SEND with a `sourceDevice` (and `sourceLeft` / `sourceRight`) takes two of that device's extra (aux) outputs instead of the track's output: a console channel's bus assignments, aux and cue sends. The compiler finds the device's node in the source track's chain; its tap time is the latency of the chain up to and including that device, so the bus's delay compensation aligns it like any other input. The engine reads the node's aux buffers (filled when the source track ran, an earlier level) and skips them while the source is muted or soloed away.
- **Channels and slot room.** A signal carries up to 16 channels (`kMaxChannels`, a 9.1.6 bed), one per speaker of its `ChannelLayout`; layouts convert by speaker (`conversionMatrix`: heights fold into the ear-level speaker below at -3 dB, wides into front and surround). A track's slot holds its own channels and its destination's (its fader converts: the surround panner or the conversion), so a stereo track feeding a 7.1.4 master works in 12 channels. Slots start with two channels and an 8192-sample delay ring. When the compiler finds a track needing more (`RenderTrack::bufferChannels`; a bus also counts its sends' channels), it allocates `SlotBuffers` on the message thread (channels, and a delay ring a power of two at least the track's compensation delay, from 1024) and hands them over in the graph. The engine `std::swap`s them into the slot when it applies the graph (moves, no allocation), and the old buffers stay in the graph, freed with it on the message thread. Slots never shrink; `prepare()` keeps each slot's room at the new block size. The compiler tracks what each slot was given (`GraphBuilder::room_`, reset by `setRenderFormat`). A graph that replaces one never posted inherits that graph's room (`EngineController::publishGraph`), so no promised room is lost. A track whose slot lacks room is silent rather than wrong (`processTrack`).
- **The 3D panner.** `engine::SpatialPanner` (engine/SpatialPanner.h) builds, on the message thread, a VBAP mesh for a layout: the speakers' unit vectors (BS.2051 directions, `directionOf`), virtual speakers for gaps (straight up or down when no speaker is above or below, shared by the ear-level ring; ring fillers for gaps over 160°), and the convex hull by brute force over every triple (at most about 20 points): a plane through three points with every other point on one side and the listener inside is a face. A face holding more than three points (a symmetric quad, the top layer) gets a virtual speaker in its middle, shared equally by its points, and is fanned into triangles. Each triangle keeps the inverse of its 3x3 speaker matrix, so a gain is g = L^-1 p; a point's gains are the triangle's (virtual vertices expanded into their shares), power-normalised. `spreadGains` sums the powers of the point gains over rings of directions in a cap of `spread` x 180° (area-weighted), and takes the square root: energy-preserving spread. `effectiveSpread` widens a source moving in (distance) towards the whole sphere. `engine::Decorrelator` holds one cascade of four Schroeder all-passes per output channel, with distinct prime delays. The compiler gives a mono or stereo track with `pan3d` and a multichannel destination its position, its four automation curves, a panner shared by every graph for that layout (`GraphBuilder::panners_`) and decorrelators of its own, kept from graph to graph (`decorrelators_`, replaced only when its channels or the sample rate change). The engine evaluates the position in the multichannel fader (`spatialMatrix`): automation at the fader's time, LFOs over it (`ModulationTarget::Kind::azimuth`...), each input from its direction (a stereo track's sides ±30°). The direct part, `sqrt(1 - size)`, becomes the fader's matrix (ramped like any). The diffuse part, `sqrt(size)`, goes from a mix of the inputs through each output's decorrelator (in the slot's group scratch), its gains ramped across the block. The moving position is published for the UI (`getMovingSpatial`).
- **The height-aware virtualizer.** `dsp::SurroundVirtualizer` renders every speaker as five image-source paths: direct, floor, ceiling, nearest side wall and front/back wall, in a 5 x 6 x 2.7 m room. A path has its own pinna filters, chosen by its direction (elevation notch, overhead band, rear shelf, made power-neutral), and its own delay line. Both ears read that line with precomputed Lagrange taps and their own Brown-Duda head shadow, from the 3D angle between the path and the ear. `configure()` sets every path's filters, taps and makeup gain without allocating. It runs on the audio thread when the layout, the output or the room changes, and clears a reflection's line when the room turns it back on. `arrivals()`, `pinnaCue()` and `pinnaGain()` expose the geometry and the filters to the tests.
- **ADM objects.** `GraphBuilder::setObjectRendering()` picks how object tracks (`track::isObject` on a 3D-panned mono or stereo track) are compiled:
  - `inBed`: panned into the bed, like any 3D-panned track (monitoring).
  - `apart`: an ADM export. An object leaves its destination's `busSources` / `masterSources`. Its fader writes its own one or two channels instead of the VBAP matrix, with the position still worked out and published. Its compensation delay lines it up with the master output (the master input waits for it too). `RenderGraph::objects` lists them.
  - `outputs`: apart, and `writeRendererOutputs()` puts the bed's channels and then the objects' on the device outputs (`SurroundRendering::renderer`).
- **The ADM BWF export.** `Exporter::runAdm()` compiles with objects apart and renders offline. After each block it reads each object's position (`getMovingSpatial`, else the track's own settings) and queues the bed and object channels to `BlockWriter`, a writer thread with a fixed pool of blocks over `adm::Bw64Writer`. At the end it turns the positions into `adm::ObjectBlock`s and simplifies them. `adm::documentFor()` writes the axml; `trackEntries()` gave the chna before the audio. `adm::polarToCartesian()` is ITU-R BS.2127 section 10.
- **The ADM-OSC bridge.** `session::AdmOscBridge` (owned by the application, set from *Preferences > Renderer*) numbers the object tracks the way the export and the outputs do. On a message-thread timer it sends what moved as OSC 1.0 bundles over `juce::DatagramSocket`, and everything once a second. `session::osc` encodes and decodes the packets (no OSC library).
- **The video export (the mix in the movie).** `Exporter::prepareVideo()` takes the first clip of the first video track that plays, asks `video::keyFrameAtOrBefore()` for the key frame at or before the clip's offset (a copy can only start on one), and renders the mix offline from where that frame sits on the timeline to the clip's end into a temporary float WAV beside the destination (silence first if that is before zero), stereo if the codec holds fewer channels. `muxVideo()` then calls `video::muxAudioIntoVideo()`. Every backend copies the picture's compressed packets as they are (no decoding) and encodes the mix through `detail::MixReader`. The reader pads the silence and puts the channels in the container's speaker order: each `juce::AudioChannelSet::ChannelType` has a channel-mask bit (`speakerBit`, the WAVE bits, then FFmpeg's wides and top sides), and channels go in bit order. `Exporter::movieSpeakers()` names a layout's speakers (5.1's surrounds as backs, 7.1's as sides). Packets are taken in decoding order. A picture shown after the end is held back, and written only if one shown before the end follows it (with B-frames, earlier pictures are predicted from it). Once a packet is decoded at or after the end, nothing later is needed. The backends:
  - `FfmpegMux`: the movie's container, with its codec tag where the container knows it. AAC via FFmpeg's encoder: its priming goes before zero (an MP4 edit list; Matroska keeps the negative time). PCM is 24-bit, or 32-bit in an MP4.
  - `MediaFoundationMux` (JUCE-free, Windows headers first): `IMFSourceReader` with no decoder, `IMFSinkWriter` to an MP4 with MF's AAC encoder (1, 2 or 6 channels; 44.1 or 48 kHz; up to 192 kbps). With no decode times it stops after 17 held pictures (H.264 reorders at most 16).
  - The built-in AVI muxer: Motion-JPEG frames copied, 24-bit PCM under each frame (WAVEFORMATEXTENSIBLE with its mask above two channels), `idx1`.
- **The sound of a video.** `video::readSound()` (video/VideoSound.h) decodes a movie's main audio stream block by block into a `SoundSink` (begin with the channels, rate and speakers; write planar float blocks; progress), never holding more than a block: the built-in AVI reader (PCM, its WAVEFORMATEXTENSIBLE mask), else FFmpeg (`readSoundWithFfmpeg`: only the audio stream is read, the others discarded; speakers from `AVChannelLayout`) or Media Foundation (`mf::readSound`, JUCE-free: the source reader decoding to float, its `MF_MT_AUDIO_CHANNEL_MASK`). `detail::SoundFeeder` lines the sound up with the picture's time zero from the first block's time stamp: an encoder's priming before zero is skipped, a late start is preceded by silence. Speakers a movie does not name are taken from its channel count (`defaultSpeakers`). `video::decodeAudio()` (the tests' whole-buffer decoder) gathers the same stream. `extractSound()` writes it to a 32-bit float WAV. `ui::videoSound::Job` (a `ThreadWithProgressWindow`) extracts on its thread into `getFolder(project)` and places each on the message thread: `place()` makes one mono track for one channel, one stereo track for two, and otherwise a mono track per channel whose clip has that `sourceChannel`, named and panned by speaker (a back pair is the rear pair when there are sides too), in one undo transaction, after the movie's video clip's track and in step with it (`placementFor`) or at the playhead.
- **ARA tracks.** A track whose ARA plug-in plays its clips (`AraHost::rendersClipsOf`: bound, in the first slot, not bypassed) gets no clip sources from the compiler (`GraphBuilder::setClipsPlayedElsewhere`). Its chain starts with the plug-in, whose playback renderer reads the clips' audio through the host and plays its regions at the transport's position. An ARA device anywhere but the first slot is left out of the chain. ARA lets a renderer's regions change only while it is not processing, so `ProcessorNode::reconfigure()` takes the node out of play: it holds the node's spin lock, releases the processor, applies the change and prepares it again at the node's rate and block size. The audio thread only try-locks (`ScopedTryLockType`); a block that finds the lock taken outputs silence instead of waiting.
- **A mono master.** The compiler gives the graph a stereo `masterLayout` and sets `masterMono`, so tracks, panning, sends and the master's devices run exactly as for a stereo master. The engine averages the master's two channels onto both (`AudioEngine::sumMasterToMono`) where the tracks arrive (before the master's devices) and again after the master fader, before the capture and the outputs: every speaker plays the mono mix, and the master meter reports one channel. A one-channel capture of it (a real-time bounce) takes channel 0; a one-channel stem stream averages the track's two sides (`CaptureStream::writeAveraged`). The exporter writes a mono master's mix as one channel (`engine::ChannelLayout::mono()`), and marks the stems of the tracks feeding it `monoSum`.
- **Offline renders are not monitoring.** While an offline render is active (`offlineActive_`), the output stage writes a surround master's channels to their own outputs, or the ITU fold-down into fewer, whatever the surround monitoring mode (virtualizer, device order) says.
- **Routing.** A track feeds its output bus, else its folder, else the master. Busses pull their inputs (so parallel tracks never write to shared buffers). The compiler refuses any edge (output, send, aux return, sidechain) that would close a loop.
- **Delay compensation.** Each track's output latency is computed from its devices and inputs; every source is delayed (per-slot ring buffer, up to 8192 samples) to match the latest path into the same destination, iterated to a fixed point. Exports skip the total latency so files line up with the timeline.
- **MIDI.** Notes are rendered sample-accurately per block (note-offs first); stop, locate and loop wraps send all-notes-off.
- **Per-note expression (MPE).** A NOTE may carry pitch (semitones, ±48), pressure and slide (0..1) curves, stored as `"beat:value;..."` from the note's start (`note::getExpression` / `setExpression`; `thinExpression` drops points a straight line passes within a tolerance of, keeping jumps). A MIDI clip with any expression compiles as MPE (`RenderMidiClip::mpe`): the compiler gives each note a member channel (2..16, the least recently started of the free channels, else the one freed soonest) and copies the curves into one pool (`RenderMidiClip::expression`, each note keeping first/count per kind). The engine is stateless per block, as for notes. Before a note-on it sends the note's channel its starting bend, channel pressure and CC 74, then polyphonic aftertouch after it. While the note sounds it samples the curves on a grid of 128 samples aligned to the timeline, and sends a message only where the quantised value differs from the grid point before. So a flat curve sends nothing, and the output does not depend on how the blocks fall. Blocks over 1024 samples use a coarser grid (8 points a block), which bounds what the pre-sized MIDI buffer must hold. The member bend range is 48 semitones (`kMpePitchBendRange`), the MPE default and Drift's and Meld's. Controller 129 (CC lanes) is channel pressure.
  - Recording (the Recorder, with MPE input on): pitch bend, channel pressure and CC 74 on a member channel holding exactly one note go to that note's curves (scaled by the controller's bend range from the preferences). Sent while the channel holds no note, they are its next note's starting values. A value that arrives after a gap of more than 20 ms becomes a step: the previous value is held until it. Channel 1, chords on one channel, and MPE input off record controllers. Polyphonic aftertouch is always its note's pressure. The curves are thinned before they are stored.
- **Loop and varispeed.** Loop wraps split a block at the exact sample. The timeline advances `speed / sampleRate` seconds per sample; with *keep pitch* the clips are transposed back through their stretchers.
- **Pan law:** balance. At centre both sides are at unity, and panning attenuates the opposite side linearly.
- **Clip edges:** every edge gets at least a 1 ms fade; user fades are linear, crossfades equal power.

## 8. The document (session layer)

The session is a `juce::ValueTree` with a `juce::UndoManager`:

```
DOJO_SESSION  tempo (the start tempo), loop, speed, keep pitch, transpose, master volume
  TEMPOMAP      shape, bend (of the start); TEMPO* (beat, bpm, shape: jump | linear | curve, bend),
                SIGNATURE* (bar, numerator, denominator)
  MASTER        DEVICE*, AUTOMATION*
  TRACK*        kind (audio | instrument | bus), folder, mix, routing, input, monitor, arm, speed, pitch,
                format (mono, stereo, 3.1, 5.1, 7.1, 5.1.4, 7.1.4, 9.1.6, Dolby Digital, DTS; the master too),
                the 3D panner (pan3d, panAzimuth, panElevation, panDistance, panSize; automation targets azimuth,
                elevation, distance, size)
    CLIP*         audio: file, position, offset, fades, gain, stretch, pitch
      AUDIOEDIT     source (the clip's own file; `file` plays the render), from, to, rendered, bypass
        PITCH         mode (melodic | polyphonic), formants; PNOTE* (as analysed: start, end, pitch,
                      drift and level curves; as edited: new start, end, pitch, drift, gain)
        SPECTRAL      SPOP* (kind, seconds of the source, band, gain, amount, noise profile, hum...)
    MIDICLIP*     position, content offset (beats), score clef / key / grid; NOTE* (with per-note pitch / pressure / slide curves) and CC* children
    DEVICE*       type (native or "plugin" + PluginDescription), bypass, sidechain, saved state,
                  ara (the track's ARA plug-in, in the first slot)
      DEVICE*       (an insert loop's devices, in order; their lanes live on the track)
    SEND*         target bus, level, pre/post (or a device's outputs: sourceDevice, sourceLeft, sourceRight)
    AUTOMATION*   target (volume, pan, send:<id>, param:<device>:<index>); POINT* children
    TAKELANE*     name; CLIP* / MIDICLIP* (takes: they do not play; the comp is the track's clips)
    TRACK*        (folders contain tracks)
  ARA_DOCUMENTS
    ARA_DOCUMENT* factory (an ARA plug-in's factory id), archive (its edits: the plug-in's own bytes)
```

- **Undo.** Every UI gesture opens one transaction, so a fader drag, a clip move or a recording is one undo step. Removing a device stores its latest state in the detached tree, so undo restores it exactly.
- **Change tracking.** Components observe the tree. Those listeners also drive graph compilation, the unsaved-changes flag and the window title.
- **Devices.** `DeviceManager` owns the live processor behind every DEVICE (created on demand, restored from its saved state, prepared at the device's rate). Parameter changes made in device editors or plug-in windows mark the project as changed; states are written into the tree on save.
- **Content length.** `Session::getContentEnd(owner)` says how far an owner's material runs: the whole arrangement for the master, a track's last clip end, or for a bus or folder the latest end of whatever feeds it (routing, membership, sends, MIDI, aux sources, recursively; inactive tracks feed nothing). The tape machine's deck sizes its reels with it. Devices read the transport's time from the play head on the audio thread and publish it in an atomic (`TapeA800::getTapeSeconds`); the deck reads that and never touches the play head itself.
- **ARA.** `AraHost` (owned by `Project`) keeps one ARA document per plug-in factory, through `juce::ARAHostModel`. A document holds a musical context (the tempo as tempo entries and 4/4 bar signatures, readable as content), a region sequence per ARA track, an audio source per audio file (or per clip, for a clip with native edits), and an audio modification and playback region per clip. A source's persistent id is its file name and length; its samples come from the decoded asset, or from the file through a reader of its own when the asset is streamed, on whatever thread the plug-in reads from.
  - **Binding.** `DeviceManager::onProcessorCreated` fires after a device's state is restored and before its node is prepared. A track's ARA device is then bound: the VST3 component's `ARA::IPlugInEntryPoint2::bindToDocumentControllerWithRoles` with the playback renderer, editor renderer and editor view roles.
  - **Following the session.** Changes trigger a coalesced `synchronise()` in four phases: (1) renderers give up the regions they lose (out of play); (2) one edit cycle (`ARAEditGuard`): tempo, removed clips, sequences, new or changed clips (the time-stretch flag where the factory supports it), unused sources and sequences; (3) a pending archive is restored once no clip waits for its audio; (4) renderers take their new regions (out of play).
  - **Native edits.** A clip with an AUDIOEDIT (PITCH, SPECTRAL) has an audio source of its own (key `clip:<id>`, persistent id `<file>#<length>#clip-<id>`) reading whatever file the clip plays: the edits' render, or its own file before the first render or while bypassed. So the plug-in plays after the native edits. When that file changes with the same length, rate and channels, the source changes in place: samples access off (which waits for reads under way), the file and asset swapped, `updateAudioSourceContent` with samples affected in the edit cycle, access on after it; the plug-in keeps the clip's modification and region and reads the audio again. When the AUDIOEDIT comes or goes, the clip moves between the file's shared source and its own: before the edit cycle its modification (and its old source) is stored to a partial archive (`storeObjectsToArchive` with a filter), and in the cycle, once the new modification exists under the same persistent id, restored into it (`restoreObjectsFromArchive` with a filter; the old source's state mapped onto the new one only if it is new, the clip's alone and reads the same file). A same-key source whose audio changes shape is made again.
  - **Persistence.** `storeArchives()` runs before saving and writes each document's archive into ARA_DOCUMENTS. Opening a project reads the archive when the document is created and restores it (`restoreObjectsFromArchive`) once the regions exist, before the plug-in first plays.
  - **Lifetime.** ARA lets a plug-in's extension objects go before or after their document controller, but the document's code lives in the plug-in's module, which its last instance may unload. So `DeviceManager::onProcessorRemoved`, called while the node is still alive, takes the plug-in's regions, releases its binding and, for a document's last plug-in, stores the archive into the session (not undoable, so undoing the removal brings the edits back) and takes the document down. A synchronous change message goes out first, so the clip editor deletes the plug-in's editor while the plug-in still exists.
  - **Editors and transport.** For a clip on a bound track, the clip editor embeds the plug-in's editor (`createEditorAndMakeActive`, unless it is open in its own window) and passes the selection to its editor view (`showSelection` → `notifySelection`). The plug-in's transport requests are posted to the message thread: play, stop and locate go to the engine controller, and the cycle range and switch to the session's loop.
- **Tempo map.** `time::TempoMap` is built from TEMPOMAP whenever it changes and held, immutable and shared, by the session and the render graph (the audio thread never sees a map being built). Tempo is linear in beats within a segment, so a beat's time is closed-form (60 / k · ln(t / t0)); curves are sub-ramps sampled evenly in beats and in tempo. Signatures change at bar starts and bar|beat|tick counts in the signature's beat unit. Tempo edits retime MIDI clips (musical: they keep their beats); audio, video, automation and time-locked clips keep their seconds.
- **Audio edits.** `AudioEdits` (owned by `Project`) keeps, per edited clip, its decoded source region (`Material`, shared with the jobs), the spectral result (keyed by the operations) and the pitch renderer's per-span cache. Every edit is an undoable change of AUDIOEDIT; a listener marks the clip dirty and, 120 ms later, a background render runs: the spectral operations on the region, then the pitch edits on their result (only edited spans, crossfaded in, cached), written with the rest of the source into a new 32-bit float WAV in the render folder. The file is loaded through `AudioAssetCache` before the clip's `file` (set without undo) points at it, so playback never meets a missing file; the previous render is deleted when nothing refers to it. Undo or redo change AUDIOEDIT and so render again; removing AUDIOEDIT gives the clip its source back. Opening a project re-renders what is missing; exports wait (`waitUntilIdle`).
- **Drum kits.** A kit is a Drum Rack preset (`kit="1"`, `machine`, and a DEMO of step lanes) compiled in from resources/presets/kits. Its pads name their samples as `kit:<machine>/<sample>.wav`. `devices::kits` resolves such a reference to `<library>/<machine>/<sample>.wav`, unpacking the machine's archive (its WAV files, deflated: resources/kits/<machine>.zip compiled in as binary data for the Linn machines; for the Roland and Akai ones, 127 MB, resources/drum-machines/<machine>.zip copied by `dojo_copy_drum_machines` into "Drum Machines" beside the application and the test runner) into the library folder first if the file is missing: one machine at a time under a mutex, each sample written to a temporary file and moved into place. Drum Rack, Impulse and Sampler write a sample inside the library back as its reference (`referenceFor`), so projects and presets do not depend on where the library is. The browser's DRUM KITS list previews a kit by rendering its demo (`presets::renderDemo`: a `DrumRack` restored from the kit, fed the lanes' note-ons with swing at the engine's rate, ring-out faded, peak under -1 dBFS; a few kits' renders cached), then `PreviewService::preview(name, audio, rate)` hands the finished buffer to the PreviewPlayer like a decoded file.
- **Beat Maker Mode.** `ui::BeatMaker` is a `juce::KeyListener` on MainComponent, so it sees a key after the focused component has passed on it (a text field keeps its letters) and before the window's KeyPressMappingSet (A to P win over plain-letter shortcuts). Keys A..P (no Ctrl/Alt/Cmd) are pads 0..15, MIDI 36..51, velocity 100 or 127 with Shift. A pad's note-on/off go to the target track as *targeted* live MIDI (`LiveMidiQueue::push(message, trackId)`), which the engine plays on that track only and the recorder never captures. Key repeats are ignored while a pad is held; releases come from `keyStateChanged` plus a 30 ms poll of `KeyPress::isKeyCurrentlyDown`, so a key released while the focus moved still ends its note. Recording is the UI's own, not the Recorder's: Record in Beat Maker Mode with a MIDI clip selected sets MainComponent's beat-recording state and starts the transport (a Recorder take on the clip's armed track would `clearRange` the clip). On key-down the pad takes the heard playhead (the last frame's HeardPosition, extrapolated by the time since, wrapping at the loop end) and maps it into the clip's content as the engine does (`contentBeatAt`: offset + timeline beats since the clip's start or its loop iteration, iterations measured in timeline beats, times the track's speed); on key-up it adds the note (length by the playhead, or by the clock when the playhead jumped back over a loop or stopped; at least 1/64 beat) with `Session::addNote`. One pass is one undo transaction ("Record Beats"), reopened if anything else was done in between. The beat recording ends with the transport (Stop, Space, Record, an ARA plug-in, Stop at End: noticed on the next frame).
- **Files.** A session is saved as XML (`.dojo`, format version 2; version 1 files still load). Clip paths are stored both absolute and relative to the session file, and the relative path wins on load.
- **Audio.** `AudioAssetCache` decodes files up to 10 minutes into memory and streams longer ones from disk, with a min/max peak overview for drawing either way.

## 8a. Licensing and hardening

- **Keys.** `licensing::LicenseKey`: a small payload (version, tier, serial), an Ed25519 signature (RFC 8032, SHA-512; Monocypher's `crypto_ed25519_check`, which refuses non-canonical S) over a domain-separated message, and a CRC-16, in Crockford Base32. Only the public key is in the binary (`PublicKey.cpp`, masked and cross-checked); keys are made by a private generator kept off the repository. Revoked serials are listed in `PublicKey.cpp`.
- **What is allowed.** `LicenseManager` keeps only the key's text and verifies it on every evaluation, so the tier always comes from the signature. The application's manager publishes the tier to `licensing::gate` (atomics with a keyed check value, any thread); everything asks `gate::allows(Feature)`: `MainComponent` (commands off while locked), `Exporter`, `Session` (format and panner setters), `DeviceManager` (the pro devices; dropped on a downgrade, their state kept), the browser, menus, pickers and Preferences tabs.
- **The lock.** No license: `MainWindow` puts a modal `LicenseLock` over everything but the title bar; only the close and maximise buttons pass through. Every command but full screen, License... and Quit is disabled; the other windows hide; the transport, recording and preview stop. A change of tier rebuilds the main component.
- **What the sound card plays.** `engine::OutputGuard`, applied by `AudioDeviceHost`'s callback after `AudioEngine::process` to every output channel: mute or clean. `app::LicenseGuard` sets it from the licence, the running processes (`capture::findRecordingSoftware`), the output device and a debugger check (the free trial is silenced while a recorder runs or the output is a virtual device).
- **The free trial's ledger.** `DemoLedger` keeps one record sealed with a keyed BLAKE2b bound to the machine, in several redundant locations that heal each other. The trial ends on expiry, clock rollback, tampering or a missing record; the time used is floored by the file system's own timestamps.
- **Hardening.** `app::hardening::applyProcessHardening` (startup) restricts the DLL search path and sets image-load mitigations on Windows. `licensing::integrity` self-hashes the executable (keyed BLAKE2b; a marker stamped in by `tools/stamp_integrity.py` after the build) and locks a modified copy; `DOJO_TAMPER_CHECK` gates it, and an unstamped binary is not enforced. `DOJO_HARDENING` adds exploit mitigations at build time (Control Flow Guard, high-entropy ASLR, DEP, CET on Windows; full RELRO, PIE, stack protector, FORTIFY on GCC/Clang). `licensing::obf` hides a few sensitive strings. None of this resists a determined reverse engineer who controls the machine; it raises the bar against casual patching, injection and script tools.

## 9. Start-up and shutdown order

```
initialise: logger -> look-and-feel -> settings -> AudioEngine -> AudioDeviceHost (opens the saved or
            default device, enables MIDI inputs; audio starts) -> EngineController -> PluginManager
            -> Project (devices, compiler, ARA host) -> Recorder, Exporter, PreviewService -> MainWindow
shutdown:   MainWindow -> Exporter, Recorder, PreviewService -> AudioDeviceHost (device stopped; no callback in
            flight) -> Project -> PluginManager -> EngineController -> AudioEngine (frees the last
            graphs and their devices) -> settings -> look-and-feel -> logger
```

Inside `Project` the ARA host is declared after the devices and the compiler, so it is destroyed first: its documents are taken down while their plug-ins, and so the plug-ins' modules, are still there.

## 10. Windows / Linux parity policy

* **One code path.** Platform differences live only inside JUCE and the build scripts.
* **Plug-in formats: VST3 and CLAP only.** Both exist on both OSes. LV2, LADSPA and AU are deliberately disabled because they would create features that only one OS has.
* **Audio back-ends** are platform-native, with feature-equivalent capabilities. Windows: ASIO, WASAPI (shared/exclusive), DirectSound. Linux: ALSA, JACK. PulseAudio and PipeWire are reached through their ALSA PCM plug-ins and PipeWire's JACK implementation.
* **Visual parity:** embedded Inter and JetBrains Mono fonts, plus JUCE-drawn window chrome.
* **Vendored code** (JUCE and the codecs it bundles) is compiled without warnings. Dojo's own targets use JUCE's strict warning set, and CI treats those warnings as errors.
* **CI** builds, tests and smoke-runs the real app on Ubuntu (GCC and Clang) and Windows (MSVC) for every pull request.

## 11. Licensing note

JUCE 9 is dual-licensed: AGPLv3 or a commercial JUCE licence. The bundled ASIO SDK is GPLv3 or a Steinberg licence. Distributing The Dojo as closed source therefore requires a commercial JUCE licence and a Steinberg ASIO licence. Distributing it as open source requires an AGPLv3-compatible licence. LAME is LGPL 2.0 or later and is linked statically, so a binary distribution must let users relink against a modified LAME (or ship it as a shared library). The CLAP SDK and Signalsmith Stretch are MIT. The ARA SDK (fetched at configure time, compiled into the host) is Apache 2.0, which asks for its notice in distributions. The ARA plug-ins themselves (Melodyne, VocAlign) are their makers' commercial products and are not part of The Dojo. The embedded fonts are SIL OFL 1.1.
