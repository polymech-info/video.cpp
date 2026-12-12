# Tanit dubbing — local pipeline and swappable providers

**Current plan · 2026-12-11 · design only.** Build the homegrown `pipeline`
provider first. The first deliverable is deliberately smaller than a dub:
extract one audio track from a local video into a verified speech WAV.
Library first, standalone package tests second, Tanit CLI third. The managed
ElevenLabs design below is a later provider, not a prerequisite. The appended
conversation is research, not the implementation order or a verified tariff.

## Package dependencies and execution sequences

Proposed design. Solid arrows point from consumer to dependency. Dashed arrows
show runtime calls through injected adapters, sidecars or network boundaries.
The standalone test host can supply tools directly without Tanit settings.

```mermaid
flowchart TD
    CLI["pm-video / tanit-cli"] --> API
    Viewer["Local players: mpv, Android, other apps"] --> API
    Worker["Headless dubbing worker"] --> API
    Worker -. publish .-> HLS["HLS packager and private media store"]
    Browser["Browser or native HLS player"] -. submit URL .-> CMS
    CMS -. queued pipeline job .-> Worker
    Browser -. play video .-> HLS
    subgraph Video["packages/video.cpp"]
        API["pm::dubbing job API"] --> Pipeline["Pipeline provider"]
        API --> Remote["Managed and BYOK providers"]
        Pipeline --> Timeline["Timeline, checkpoints and read-ahead"]
        Pipeline --> Media["MediaAdapter: probe, decode, mux"]
    end
    Pipeline --> Audio["packages/audio.cpp: PCM, DME, VAD, ASR, TTS and mixing"]
    Pipeline -. translation .-> LLM["Host adapter / packages/llm.cpp"]
    Media -. desktop or worker .-> Runner["FFmpeg adapter"]
    Runner --> Commons["packages/commons.cpp: process and settings APIs"]
    Runner -. argv .-> Tools["ffprobe / ffmpeg executables"]
    Audio -. optional .-> Models["ONNX Runtime / Whisper"]
    Remote -. managed .-> CMS["pm-pics: tanit-dubbing"]
    Remote -. BYOK .-> EL["ElevenLabs Dubbing"]
    CMS -. workspace key .-> EL
```

The extraction command calls `MediaAdapter` through `pm::video::dubbing::extract`
directly. It does not create a provider job. Neither audio.cpp nor video.cpp
depends on the viewer, CMS implementation or queue.

### 1. Extract and verify a speech WAV

```mermaid
sequenceDiagram
    participant H as CLI host
    participant V as video.cpp extract
    participant F as FFmpeg adapter
    participant A as audio.cpp WAV inspector
    H->>V: Source, stream selection, destination and operation
    V->>F: Probe source
    F-->>V: Streams, start times and duration
    V->>V: Select audio index and validate destination
    alt Invalid selection or destination
        V-->>H: Typed error before decode
    else Valid selection
        V->>F: Decode selected stream to owned stage
        F-->>V: Child exit or cancellation after reap
        opt Decode succeeded
            V->>A: Inspect PCM format and frame count
            A-->>V: Verified metadata or error
        end
        alt Verified and not cancelled
            V->>V: Publish atomically without replacing existing files
            V-->>H: Receipt with stream, offset and frames or publish error
        else Decode, validation or cancellation failure
            V->>V: Discard owned stage
            V-->>H: Typed error
        end
    end
```

### 2. Local pipeline: prepare once, render per language

```mermaid
sequenceDiagram
    participant P as video.cpp pipeline
    participant M as Media adapter
    participant A as audio.cpp
    participant C as Artifact cache
    participant T as Translation adapter
    P->>M: Probe selected stream
    P->>C: Look up source artifacts
    opt Separation enabled and stems missing
        M->>A: Stream full-band PCM with timestamps
        A->>C: Save aligned dialogue, music and effects
    end
    opt Background requested and bed missing
        P->>A: Prepare bed from stems or retain source for ducking
        A-->>P: Reusable background reference
    end
    alt Timed subtitles supplied
        P->>A: Parse and normalize SRT or VTT
    else Timed transcript missing
        P->>A: Scan and transcribe dialogue or original speech PCM
    end
    P->>C: Checkpoint timed cues and source references
    loop Each target language
        opt No matching target subtitles or cached translation
            P->>T: Translate cues preserving IDs
            T-->>P: Timed target text
        end
        P->>A: Synthesize missing takes and fit to timeline
        P->>A: Mix placed speech with selected background recipe
        A->>C: Checkpoint finished soundtrack
        P->>M: Mux original video with finished soundtrack
        M-->>P: Target artifact or recoverable mux failure
    end
    Note over P,C: Retry mux from the saved mix without rerunning synthesis
```

### 3. Local playback: cached track or rolling read-ahead

```mermaid
sequenceDiagram
    participant V as Player adapter
    participant S as Read-ahead scheduler
    participant C as Range cache
    participant P as Pipeline
    V->>S: Open source with target and playback generation
    S->>C: Find matching finished track
    alt Complete track available
        S-->>V: Attach aligned audio and retain original track ID
    else Rolling playback supported
        loop While session is active
            V->>S: Media time, speed and pause state
            S->>C: Measure contiguous playable lead
            opt Below watermark and within budget
                S->>P: Prepare earliest missing range with generation ID
                P-->>S: Timed speech and required background ready
                S->>C: Commit verified ranges for matching source
            end
            alt Current generation has enough ready audio
                V->>C: Read prepared PCM at media time
                C-->>V: Aligned samples
            else Underrun
                S-->>V: Pause for refill or apply chosen fallback
            end
            opt Seek or loop jump
                V->>S: New generation and actual restart position
                S->>P: Cancel obsolete work and reset discontinuous scans
                Note over V,S: Ignore late playback callbacks from prior generations
            end
        end
    else No rolling support
        S-->>V: Offer full render or keep original audio
    end
```

### 4. Remote providers: managed jobs versus direct keys

```mermaid
sequenceDiagram
    participant H as Host
    participant D as C++ provider adapter
    participant G as Tanit CMS
    participant DB as PostgreSQL
    participant E as ElevenLabs
    alt Managed account
        H->>D: Request quote for staged source
        D->>G: Quote verified media and targets
        G-->>D: Priced plan
        D-->>H: Show credit requirement
        H->>D: Confirm plan
        D->>G: Submit with idempotency key
        G->>DB: Reserve credits and persist owned intent atomically
        G-->>D: Accepted job ID
        D-->>H: May detach
        G->>E: Create project with reference and webhook ID
        E-->>G: Project ID
        G->>DB: Persist project and prepaid commitment
        loop Each target
            G->>E: Queue language with voice settings
            E-->>G: Language ID
            G->>DB: Save target mapping and commitment
        end
        E->>G: Project or language event
        G->>DB: Persist verified event before acknowledgement
        G-->>E: HTTP 200
        opt Missing or ambiguous event
            G->>E: Reconcile provider state
            E-->>G: Current project and target states
        end
        G->>DB: Apply state and accounting idempotently
        D->>G: Resume and read owned job status
        G-->>D: Persisted targets and authorized artifact references
    else Direct BYOK
        H->>D: Submit with local credentials
        D->>D: Save local intent
        D->>E: Create project and queue targets separately
        E-->>D: Provider IDs saved locally
        loop Until terminal or detached
            D->>E: Poll project and language states
            E-->>D: Status and available outputs
        end
    end
    D-->>H: Per-language receipts for local download and processing
```

The managed sequence shows successful submission. An uncertain upstream POST
enters `submission_unknown` for reconciliation, never an automatic paid retry.

## First vertical: `video dubbing extract`

Given a video, select one **audio stream**, leave the original untouched and
produce mono 16 kHz signed PCM16 WAV for speech recognition. This is decoding
and downmixing, not speech/music separation, cloning, translation or a silent
video export. Keep the original for final mux and any later full-quality mix.
No account, network, model download, target language or wallet call is needed.

### What to reuse

- [video.cpp CMake](../CMakeLists.txt) already exports `pm::video`, links
  `pm::audio` when present and sets `PM_HAS_AUDIO_IO`. The standalone build
  looks for `pm-audio` via `find_package`; a sibling directory alone is not a
  target. Require the audio target when explicitly enabling this slice; keep
  existing video-only builds working. Do not require `PM_VIDEO_RECORD_ENGINES`.
  [MfVideoAudioMux](../src/mf_audio_mux.cpp) feeds a Windows recording sink
  from live capture; it is not a demuxer for existing files.
- [audio.cpp WAV](../../audio.cpp/include/pm/audio/stt/wav.hpp) provides
  `pm::stt::read_wav_16k` for a small fixture and downstream ASR. It allocates
  the whole waveform and resamples, so it cannot prove the original file's
  format. Add a bounded WAV inspection helper alongside `whisper_wav.cpp` in
  audio.cpp for production verification (format, frames, duration, truncation).
  [decode_edit_wav](../../audio.cpp/include/pm/audio/decode_pcm.hpp) handles
  bounded audio edits, not selecting AAC tracks inside MP4. Don't decode twice.
- Later reuse [voiceover](../../audio.cpp/include/pm/audio/tts/voiceover.hpp)
  cue merging, placement and `render_timeline` for translated cues. Its
  [build gate](../../audio.cpp/CMakeLists.txt) is `PM_AUDIO_SPEECH_CLIENTS`;
  extraction must work with that **off**. Evaluate separating the pure timing
  code before requiring it on mobile. Keep ASR, translation and TTS injected;
  a homegrown pipeline isn't automatically offline if a stage uses cloud AI.

### Two independent choices: job provider and media adapter

Proposed public contract in `video.cpp/include/pm/video/dubbing/`, implementation
in `video.cpp/src/dubbing/`. Keep `pm::dubbing` for the job API below.
`pm::video::dubbing` owns video preparation. audio.cpp must not link back to
video.cpp. Illustrative C++20 value types and injected functions, not a new
global registry. `Result<T>` denotes a typed success or error.

```cpp
namespace pm::video::dubbing {
struct StreamIndex { unsigned value; };  // absolute container index
struct DefaultAudio {};
using Selection = std::variant<DefaultAudio, StreamIndex>;
struct SourceVideo { std::filesystem::path path; };
struct SpeechWav { std::filesystem::path path; };
struct ExtractRequest { SourceVideo source; Selection audio; SpeechWav destination; };
struct ExtractedAudio {
    SpeechWav file;
    StreamIndex stream;
    std::uint64_t frames;
    std::optional<std::chrono::microseconds> offset_from_video;
};
struct MediaAdapter {
    std::function<Result<MediaInfo>(const SourceVideo&, Operation&)> probe;
    std::function<Result<void>(const SourceVideo&, StreamIndex,
                               const SpeechWav& stage, Operation&)> decode;
};
Result<ExtractedAudio> extract(const ExtractRequest&, const MediaAdapter&, Operation&);
}
```

`MediaInfo` carries container duration and typed streams (index, kind, codec,
default disposition, language, rate/channels and start time where known).
`Operation` supplies stable job/attempt IDs, stop token and progress sink
(stage, optional fraction, elapsed time). `extract` owns selection, validation,
staging and publication; adapters only probe and decode. A fake, FFmpeg and a
future native decoder must pass the same contract. No CLI strings, raw JSON,
settings reads or FFmpeg headers in the public API.

### Provider selection

[settings_store.cpp](../../commons.cpp/src/settings/win/settings_store.cpp)
derives `known_providers()` from build-enabled `pm::llm::provider_registry_data()`;
`load_providers()` supplies connection settings, not runtime model selection.
Follow that separation. Propose `--provider` → explicit `chat.dubbing_provider`
→ `pipeline`. Do not overload `video_provider` (generation) or `tts_provider`.
Wire selection through shared settings serialization/defaults, not a Windows-only
list. Reuse existing `tanit` and `elevenlabs` identities for credentials where
available. `pipeline` is a keyless execution choice, not a fake LLM endpoint.
Expose only built capabilities; an explicit unavailable choice fails, never
falls back to a paid provider. Resolve once at submission and persist the
choice for resume. `extract` is a local preparation command even if a cloud
provider is configured; it does not submit a job.

### FFmpeg sidecar: typed boundary and distribution

Use a small private `FfmpegTools` pair and typed `Probe` / `DecodeSpeech`
argument builders. Only the adapter constructs argv and parses
[ffprobe JSON](https://ffmpeg.org/ffprobe.html) and
[FFmpeg stream mapping/progress](https://ffmpeg.org/ffmpeg.html).
No public arbitrary flags, shell command strings or parsing human banners.

- Tanit host resolves **both** binaries once via
  [`media::app::resolve_third_party_executable`](../../commons.cpp/src/process/app_exe_directory.cpp)
  (explicit, Tanit, configured app dirs, PATH and App Paths). Pass resolved
  executable paths to the adapter; report which tool is missing. Use
  [RunOptions](../../commons.cpp/src/process/process_runner.hpp) with
  `RunMode::Captured`, `use_shell=false`, separate argv, null stdin, cancellation,
  deadline and bounded capture. Drain both streams; reject truncated probe JSON.
  Parse progress across chunk boundaries, keep only a bounded diagnostic tail.
- [commons CMake](../../commons.cpp/CMakeLists.txt) excludes `app_exe_directory.cpp`
  and `app_resolver.cpp`. Inject paths and a run-to-exit function in standalone
  tests. Verify the captured runner links independently before adopting it
  there. If not, [Boost.Process](https://github.com/boostorg/process) (BSL-1.0)
  offers typed process/pipe lifetime at a dependency cost;
  [subprocess.h](https://github.com/sheredom/subprocess.h) (Unlicense) is a
  smaller C alternative requiring our own RAII, timeout and pipe handling.
  Neither types FFmpeg options. Prefer the existing runner; no dependency
  selected for addition. [avcpp](https://github.com/h4tr3d/avcpp) gives typed
  media objects but links libav libraries, so it doesn't meet the sidecar goal.
- Start with user-installed tools. Process separation avoids linking libav
  into Tanit, **not** obligations when shipping executables. Before bundling,
  review [FFmpeg licensing](https://ffmpeg.org/legal.html) for the exact pair,
  dependencies and codecs. Record versions, hashes and build configuration;
  prefer audited LGPL builds without `--enable-gpl` or `--enable-nonfree`,
  retain notices and provide corresponding source as required. No nonfree
  redistribution. Review GPL builds and patent exposure separately.

Adapter recipes (each token is an argv element; paths are absolute local files):

```text
ffprobe -v error -show_streams -show_format -of json INPUT
ffmpeg -nostdin -hide_banner -nostats -loglevel error -xerror -progress pipe:1
       -n -i INPUT -map 0:INDEX -vn -sn -dn -ac 1 -ar 16000 -c:a pcm_s16le -f wav STAGE
```

Prefer the default audio disposition, then lowest audio index. An explicit
index must exist and be audio; `0:2` is not `0:a:2`. Reject missing video or
audio before decode. Preserve the selected audio start relative to the first
real video stream for later alignment; unknown is not zero. Validate output
against the selected stream, not necessarily the entire video. Check space
and classic WAV limits (32,000 PCM bytes/s); reject oversize until chunking
or RF64 is supported. Use an owned, unique, initially absent sibling stage.
Only publish after exit zero and verified nonempty PCM, with atomic no-replace
semantics. On cancel/timeout stop and reap the child before scoped cleanup.
Return distinct missing-tool, probe, stream, decode, invalid-output, I/O,
timeout and cancelled errors. Never overwrite source or prior output.

### Next TODOs in order

1. [ ] **Library** — implement the typed preparation contract in `pm::video`,
   WAV inspection in `pm::audio`, then sidecar adapter. Fake runner tests:
   exact argv, Unicode/spaces, default vs explicit streams, non-audio index,
   unknown duration, malformed/truncated JSON, split progress, missing tools,
   nonzero exit, corrupt WAV, cancellation and destination collision.
2. [ ] **Standalone gate** — add `pm-video dubbing extract` in
   [cli/main.cpp](../cli/main.cpp) and `test-dubbing.mjs` to
   [tests/run.mjs](../tests/run.mjs) under existing CTest `pm-video-cli`.
   Supply audio and explicit tool paths in the integration lane. Generate a
   short video with two different tones, non-first default audio and a known
   offset; verify chosen tone with audio.cpp, exact WAV format, frame count
   within codec padding tolerance, offset and unchanged source. Test silent
   video, interrupted decode and no partial files. Missing tools must fail
   the required integration lane. No Tanit executable, keys or paid calls.
3. [ ] **Tanit CLI only after standalone passes** — thin CLI11 binding in
   [pm_image_cmd_video.cpp](../../../src/cli/pm_image_cmd_video.cpp):
   `tanit-cli video dubbing extract input.mp4 --dst speech.wav [--stream 2] [--json]`.
   Same index semantics and receipt as standalone; stderr for progress, stdout
   for result, Ctrl+C through `Operation`. Compare both binaries on one fixture.
4. [ ] **Next provider milestone** — `pipeline` single speaker: selected track →
   optional shared dialogue separation → speech WAV or subtitle cues →
   translation preserving cue IDs → TTS/placement → soundtrack mix → mux.
   Keep the no-model path usable while testing separation independently.
   Checkpoint per stage so a failed mux never regenerates speech. Add provider
   settings and contract tests before enabling any remote alternative.
5. [ ] **Later: read-ahead playback** — validate timed subtitles and a
   pre-dubbed track first, then rolling synthesis and interchangeable VAD/ASR
   with a simulated player clock before connecting any viewer.
6. [ ] **Web playback** — prove a headless worker can publish a growing
   dubbed video from an authorized URL. Test a browser and a native HLS
   player before adding platform-specific URL resolvers.
7. [ ] **Later only** — consider an `apps/` editor after CLI validation.
   Queue, billing and UI dependencies stay outside the media library.

## Optional source stage: separate dialogue, music and effects (DME)

**Decision:** implement separation as a standalone `pm::audio` capability,
not a dubbing provider. Start with local TIGER-DnR ONNX. Default `off` keeps
the first extraction milestone unchanged. `--separation tiger` requests a
specific model; missing weights or unsupported hardware must not silently
switch to a paid service, duck the original or discard the soundtrack.

### Once per source, before target languages

1. Extend `MediaAdapter` with a bounded, timestamped, full-band PCM reader.
   Decode the selected stream at its native rate and channel layout. **Never
   feed `SpeechWav` back into separation**: downmixing to 16 kHz mono has
   already discarded spatial and high-frequency information. Audio files
   can supply the same reader without a video dependency.
2. Separate the entire timeline, including VAD-negative regions. Keep aligned
   dialogue `D`, music `M` and effects `E` as lossless, seekable artifacts.
   Optionally derive 16 kHz mono from `D` for VAD/ASR; compare recognition
   against the original mix. Subtitles bypass ASR, **not** background
   preparation. DME groups all voices; splitting simultaneous speakers
   requires another model, and diarization alone does not isolate them.
3. Build one background bed for the chosen recipe. For each language, place
   synthesized dialogue on the original clock, mix with that bed and mux the
   **finished mix**, not just the voice track. Do not reapply this step to a
   provider output that already contains a background. Declare output kind
   (`DialogueOnly` or `CompleteMix`) and reject ambiguous inputs.
4. Cache stems by source content fingerprint, stream, timeline, layout,
   resampling policy, model hash and processing version. Key the bed separately
   by recipe and gains. Neither key includes target language or TTS voice.
   Coalesce concurrent requests, atomically publish verified ranges and resume
   missing work after interruption. Changing voices, adding a language or
   retrying mux must not rerun separation. Scope reuse to the owning profile.

### Swappable audio.cpp contract

Proposed `include/pm/audio/separation.hpp` and `src/separation/` with
`chunk_processor.cpp`, `tiger_onnx.cpp` and `stem_mixer.cpp`. Keep the
reader, writer, progress and cancellation contracts independent of FFmpeg,
video.cpp, ONNX and the host job system.

```cpp
namespace pm::audio::separation {
enum class Stem { Dialogue, Music, Effects };
enum class Bed { Reconstruct, SubtractDialogue, DuckMix, None };
struct Separator {
    Capabilities capabilities; // stems, layouts, rate, context, local/remote
    std::function<Result<StemReceipt>(PcmReader&, StemWriter&,
                                      const SeparationPlan&, RunContext&)> process;
};
}
```

`SeparationPlan` selects stems and an absolute sample range. `StemWriter`
receives aligned blocks with sample origin and layout. The receipt records
model revision, valid ranges, frame counts, checksums and measured processing
time. The mixer consumes these artifacts independently. `DuckMix` and `None`
need no separator. A dialogue-only backend cannot advertise DME export.

### TIGER-DnR reference and integration checks

The [audiojs ONNX card](https://huggingface.co/audiojs/tiger-dnr) identifies
[original weights](https://huggingface.co/JusperLee/TIGER-DnR) and the
[TIGER implementation](https://github.com/JusperLee/TIGER). The card labels
the weights Apache-2.0; retain attribution and verify the exact artifact and
any reused code separately. Optional download, not bundled in the APK.
Pin the revision and verify `tiger.int8.onnx` (7,320,735 bytes, SHA-256
`2189859ac7e89cf4d9d284c6f393e737aaa2b3233ed7ee424ad622012bce7bca`).
INT8 describes stored weights; execution is FP32. No Python runtime required.

- Per mono channel: 44.1 kHz, 529,200 samples (12 s), stride 176,400 (4 s).
  Centered, reflect-padded, unnormalized Hann STFT, FFT 2048, hop 512.
  `mix_spec [1,2,1025,1034]` is real/imaginary; `stems_spec [1,6,1025,1034]`
  holds D/M/E pairs. Invert each with matching normalization and exact length.
  Match reference zero-padding outside the source, unweighted three-way sum
  divided by three, then crop. Test leading and trailing overlaps explicitly.
- Start with separate L/R passes on the same grid, no independent gain
  normalization. Preserve channel order, compensate resampler delay and return
  exactly the source frame count at mix rate. Check phase and stereo imaging;
  independent inference does not guarantee coherence. Reject unsupported
  surround layouts until an explicit channel policy exists.
- Evaluate [`onnxrt::Session`](../../audio.cpp/include/pm/audio/filter/onnx_run.hpp)
  for fixed tensors, copies and session reuse. [audio.cpp CMake](../../audio.cpp/CMakeLists.txt)
  currently gates ONNX wiring under `PM_AUDIO_FILTER`; factor shared runtime
  setup so separation need not enable the filter suite. Benchmark CPU before
  GPU or [Android LiteRT](https://huggingface.co/litert-community/TIGER-DnR-LiteRT).
  Keep buffers bounded by overlap, not movie length.

### Soundtrack recipes

Use one floating-point mix clock. Gains below are linear amplitudes converted
from dB; mute is zero. `X` is the source and `N` the placed new dialogue.

- **Reconstruct:** `gM*M + gE*E + gD*D + gN*N`. Start with unity music,
  effects and new speech, original dialogue muted. Raise `gD` for voice-over.
- **Subtract:** `X - (1 - gD)*D + gN*N`. Compare to reconstruction for
  ambience preservation. Require matched sample alignment, scale and channel
  layout. Independent music/effects controls require reconstruction.
- **Duck:** `envelope(t)*X + gN*N`. Use placed speech intervals with smooth
  attack/release. Cheap voice-over, not dialogue removal: music and effects
  also dip, and original speech may remain audible.
- **None:** new dialogue alone, explicitly labeled as losing the original
  soundtrack. Check headroom and clipping after summing for every recipe.

### Standalone and pipeline tests (proposed CLI)

```text
tanit-cli audio separate input.mp4 --model tiger --stems dialogue,music,effects --dst ./stems/
tanit-cli audio remove-dialogue input.mp4 --model tiger --bed subtract --dst background.wav
tanit-cli audio isolate-dialogue input.mp4 --model tiger --dst speech.wav
tanit-cli video dubbing run input.mp4 --provider pipeline --target-lang es --separation tiger --bed reconstruct --dst spanish.mp4
tanit-cli video dubbing run input.mp4 --target-lang de --separation off --bed duck --dst german.mp4
```

The audio aliases use one separator and mixer. For MP4 the host injects the
video reader. Exporting `D+E` removes music; `M` or `E` alone exports that stem.

- [ ] Test audio.cpp alone with fake stems, impulses, silence, clips shorter
  than a window and uneven tails. Verify exact length, sample origin, stem
  order, gains, boundary continuity and cancellation. Compare real inference
  with the [reference pipeline](https://github.com/audiojs/neural/tree/main/packages/neural-separate).
- [ ] Blind-compare reconstruction, subtraction and ducking on licensed
  dialogue/music/effects mixes. Score residual intelligible speech, lost
  ambience, stereo image, clipping and ASR errors. Measure cold load,
  sustained wall time per source second, peak RAM/VRAM and phone thermals.
- [ ] Run two languages plus a retry; assert one shared separation pass,
  unchanged stem checksums and correct mux sync. Track local compute separately
  from any future cloud cost. Evaluate Bandit v2 or a metered cloud DME
  adapter only if needed; music vocal removal and speech enhancement are
  not equivalent substitutes.

## Later slice: watch a video while Tanit dubs ahead

Start with a **seekable local file**. The viewer plays already prepared audio
while `pipeline` works ahead of the playhead. This is not live microphone
interpretation. It does not require a new paid ElevenLabs Dubbing project per
window. Use a completed full-length track when available; otherwise reuse
cached utterances and generate only the missing ones. Never bill for opening
a cached track. Cloud work requires opt-in and a session spending limit.

### Choose the speech source before scheduling work

- **Pre-dubbed track:** match source fingerprint, audio stream, language and
  voice plan. Attach the time-aligned track directly. Skip VAD, ASR,
  translation and synthesis entirely.
- **Subtitles:** select a local SRT or WebVTT explicitly; use
  [`pm::subs::read_cues_file`](../../audio.cpp/include/pm/audio/subs/subtitle_writer.hpp).
  Source-language cues skip ASR. Already translated cues skip translation too.
  Apply the selected subtitle offset once, preserve cue IDs and overlaps,
  strip presentation markup and flag non-dialogue captions. Never assume a
  subtitle gap needs paid ASR. Offer gap filling separately. Later demux
  embedded text tracks; bitmap subtitles need OCR and are out of scope.
- **Audio:** read the selected original stream, never the player mix. First
  use bounded reads from the speech WAV. Later add a seekable, timestamped
  decode cursor to `MediaAdapter` so startup doesn't wait for full extraction.
  Decode continuously across adjacent windows; seek with preroll and trim by
  timestamps, not a new FFmpeg process for every utterance.

### Speech scanning is not transcription

**Recommendation:** start with existing WebRTC VAD as the low-cost baseline
and benchmark Silero as the quality candidate for film dialogue over music.
Use local Whisper as the initial timed ASR backend. VAD marks *where* speech
might occur; ASR identifies *what* was said. Neither separates dialogue from
music. Prefer recall over aggressive skipping: missing a line is worse than
examining an extra second of audio.

- [`pm::audio::SpeechActivity`](../../audio.cpp/include/pm/audio/vad.hpp)
  accepts 16 kHz mono PCM16 in e.g. 20 ms frames. Check `backend()` at runtime:
  without `HAVE_WEBRTC_VAD` it uses RMS, which measures loudness, not speech.
  In that case prefer scanning all windows over silently dropping quiet
  dialogue. Count samples in the adapter, retain onset padding and flush at
  EOF. Enforce a long-speech cut in the planner independently of the
  [gate's silence logic](../../audio.cpp/src/vad.cpp).
- [Silero VAD](https://github.com/snakers4/silero-vad) (MIT) has a
  [C++ ONNX example](https://github.com/snakers4/silero-vad/blob/master/examples/cpp/silero-vad-onnx.cpp).
  At 16 kHz the referenced model consumes 512 samples (32 ms). Pin model
  version/hash, keep recurrent state across sequential reads and reset on
  discontinuity. Compare against WebRTC on our own material; published
  [metrics](https://github.com/snakers4/silero-vad/wiki/Quality-Metrics)
  don't establish a winner for mixed soundtracks. No mandatory new runtime.
- [`whisper_local_transcribe_pcm_detailed`](../../audio.cpp/include/pm/audio/stt/whisper.hpp)
  accepts float PCM and returns timed segments even without word DTW.
  Convert only the requested span. Alternative:
  [ElevenLabs batch Scribe](../../audio.cpp/include/pm/audio/stt/elevenlabs_batch.hpp)
  takes a file and returns timed words, speakers and events. Adapt via a
  bounded temporary WAV; require authorized metering and check latency first.
  Speaker labels from separate requests aren't durable identities. A text-only
  backend needs an alignment stage before it can drive timed playback.

Proposed independent slots, shared by file export and playback:

```cpp
struct SpeechScanner {  // one instance per contiguous source cursor
    std::function<Result<SpeechSpans>(Pcm16Block, EndOfInput)> feed;
    std::function<void()> reset;
};
struct TimedAsr {
    AsrCapabilities capabilities;  // languages, segment/word times, speakers, locality
    std::function<Result<TimedTranscript>(const SpeechClip&, Operation&)> transcribe;
};
```

`Pcm16Block` and `SpeechClip` carry the absolute first sample and sample rate.
Normalize returned times to the video timeline once, including the extraction
offset. Keep gaps; don't concatenate speech and lose its original timing.
Select scanner (`auto`, `webrtc`, `silero`, `off`) independently of ASR
(`whisper`, `scribe`) and TTS. Reuse existing STT settings as defaults only
when timed results are supported. Never auto-switch local work to cloud.

### Variable windows and playback deadlines

Initial tuning values, not performance guarantees:

- Keep detector frames separate from utterances and the ready buffer. Aim for
  **10 s of source material per batch**, configurable e.g. 3–20 s, with a
  separate **30 s look-ahead** and **10 s startup** target. Start earlier
  with a short first cue if measured throughput supports it. Cap at EOF.
- Prefer cue ends or pauses; allow 200 ms speech padding and ~500 ms ASR
  context on either side of forced cuts. Carry open utterances forward. Give
  each cue one owner by start time in half-open core windows; reconcile
  overlapping ASR words by time before committing. Never speak context twice.
- Schedule the earliest missing interval first. Count **contiguous** prepared
  audio and confirmed non-speech gaps from the playhead, not total cached
  seconds. At 2× speed a 30 s lead buys only 15 s of wall time. Refill below
  a low watermark; stop at the horizon or memory/cost cap. Bound in-flight
  work. Pausing must not generate the rest of a paid film.
- Measure p95 end-to-end time to **playable** PCM (decode through placement),
  queue delay and sustained media seconds produced per wall second. Adapt
  lead to playback speed and observed latency. If production stays slower
  than playback, offer pre-rendering; a larger buffer only postpones underrun.
- Benchmark Tanit's ElevenLabs TTS route on ~10 s phrases. The reported speed
  is a hypothesis, not a ten-second SLA. Compare short context vs
  [request stitching](https://elevenlabs.io/docs/eleven-api/guides/how-to/text-to-speech/request-stitching);
  [first audio](https://elevenlabs.io/docs/eleven-api/guides/how-to/best-practices/latency-optimization)
  isn't a fitted utterance. Measure actual decoded length before committing
  placement. Never stretch the video clock to fit a late line.

Cache by source/stream, time span, cue text and context hash, language,
provider/model, voice and timing policy, **not** by rolling window number.
Record per-stage attempts, usage and artifact IDs. Coalesce in-flight matches;
looping and seeking reuse completed work. Reconcile ambiguous paid requests
before retrying. Evict decoded PCM separately from durable audio and receipts.

### Player-independent delivery

Separate **who generates** the dub (`pipeline`, managed provider or BYOK)
from **how it is delivered**. Select a sink by capability: finished file,
timed audio for a local player that already has the picture, or synchronized
video and audio for a network player. mpv is one local adapter. A browser
does not need the original file, a native plugin or a second audio clock.

`pm::video` produces finalized half-open media ranges on one source timeline.
Each range carries job, target, revision, start/end timestamps and references
to the original video, fitted soundtrack and optional captions. A sink accepts
ordered ranges with backpressure, acknowledges durable progress and finalizes
at EOF. Keep the sink's publication cursor separate from synthesis checkpoints.
Only a local player supplies a playback clock and seek generation. A headless
publisher runs forward from the last committed range, independent of viewers.
Providers returning only a complete file advertise **no incremental output**;
offer completion-only playback instead of simulating progress with silence.

### Windows mpv integration (one local adapter)

[`FileViewer_Mpv.cpp`](../../../src/win/ui_next/FileViewer_Mpv.cpp) already
applies subtitle preferences before load. [`mpv_host`](../../../src/plugins/mpv/host_mpv.hpp)
exposes pause, looping and subtitle configuration, not a timeline subscription
or external dub track. Extend the plugin boundary with optional capabilities,
not direct libmpv calls from `pm::video`. Keep old plugins usable.

1. **Prove sync first:** attach a finished track via
   [mpv `audio-add`](https://mpv.io/manual/stable/), retain the original
   track ID and restore it on disable. Observe media time, speed, pause,
   seeking/restart, track changes and EOF. mpv is the only playback clock.
2. **Rolling playback prototype:** evaluate a seekable virtual PCM/WAV track
   backed by prepared ranges via the plugin's libmpv stream API. Verify seek,
   cancellation, buffering and read-ahead behavior against the shipped build.
   Never block the UI or perform synthesis inside a read callback. Do not
   assume a growing WAV or repeated `audio-add` per chunk plays seamlessly.
   If unsupported, retain the complete-track mode.
3. On seek, loop jump, file change or close, advance the playback generation,
   cancel obsolete reads, reset scanner state and reject late callbacks by
   session/generation ID. Replan from the actual post-seek position. On
   underrun pause for refill by default, or explicitly switch to original
   audio until a safe cue boundary. Never play a delayed line over a new scene.
   For DME playback, prefer a cached bed. Otherwise schedule fixed 12 s
   windows on the source's 4 s grid independently of variable TTS batches.
   After a seek include every overlapping window; publish only ranges with
   all contributions ready. Count a range as playable only when both bed
   and placed dialogue are ready. If separation cannot keep up, offer
   pre-rendering or explicit ducking, never an unannounced mix change.

### Playback acceptance gates

- [ ] Fake-clock standalone tests: variable batch sizes, silence, continuous
  speech, overlapping cues, missing subtitles, final partial window, jitter,
  pause/seek/loop, 0.5×–2× speed, stale completions and bounded spend.
- [ ] Compare WebRTC, Silero and no VAD on labeled tutorial, podcast and
  music-heavy clips. Measure missed lines, clipped onsets, false speech
  seconds, ASR minutes, CPU and memory. Reject savings that lose dialogue.
- [ ] Replay the same source with target subtitles (zero ASR/translation),
  source subtitles (zero ASR) and cached dub (zero generation). Measure startup,
  underruns, cue drift and duplicate calls before enabling rolling playback.

## Web service: video URL in, playable dubbed video out

Example: paste a link to an authorized TikTok clip, select Spanish and confirm
the quote. The response identifies a job. As soon as the first playable prefix
is ready, open its HLS URL in a normal player **while later dialogue is still
being generated**. Offer the complete MP4 separately at the end. This is
progressive processing of a finite source, not rebroadcast of a live feed.

### 5. URL ingestion and progressive publication

```mermaid
sequenceDiagram
    participant U as Web or native client
    participant G as Tanit CMS
    participant R as Source resolver
    participant W as Headless pipeline worker
    participant S as Private HLS origin
    U->>G: Quote URL, target language and streaming output
    G->>R: Resolve authorized media, stage and probe
    alt Unsupported link or unavailable media
        G-->>U: Request file upload or direct media URL
    else Verified source
        R-->>G: Immutable source ID and duration
        G-->>U: Quote bound to source and plan
        U->>G: Confirm with idempotency key
        G-->>U: Accepted job ID and status URL
        G->>W: Dispatch reserved job via PgBoss
        W->>S: Publish initialization data and first complete A/V segments
        W->>G: Report playable prefix and stream ID
        U->>G: Read job status and request playback access
        G-->>U: Authorized HLS manifest URL
        par Produce remaining ranges
            loop Until source EOF
                W->>W: Dub ahead, mix and align with source picture
                W->>S: Commit segments then advance playlist
                W->>G: Checkpoint published duration and usage
            end
            W->>S: Seal playlist and publish optional MP4
        and Play published ranges
            loop Until playback ends or viewer leaves
                U->>S: Refresh playlist and fetch available segments
                S-->>U: Video with synchronized dubbed audio
            end
        end
    end
```

### Input and service contract

- **Start with direct HTTPS media or uploads.** A TikTok share page is not
  a video byte stream. Add a site adapter only where a permitted integration
  can return downloadable media the caller has rights to use. Embed-only,
  private, protected or unsupported pages require an authorized upload.
  Never pass an arbitrary page URL to FFmpeg. Restrict fetches to public
  destinations, recheck redirects, enforce byte/time limits, redact signed
  URLs and probe the staged copy. Use those same bytes for quote and render.
- Extend the existing proposed `/api/jobs/dubbing/quote` and create routes
  with `provider=pipeline`, `delivery=hls_event` and optional `export=mp4`.
  Start with one language. CMS owns auth, reservations and job records;
  PgBoss dispatches a worker running shared C++ without a desktop session.
  Playback GETs never start inference or generate new charges.
- Create returns `202` with `job_id` and `status_url`. Status reports
  `generation_state`, `playback_state` (`buffering`, `playable`, `sealed`,
  `failed`), `published_until_ms`, `duration_ms` and optional `mp4` artifact.
  `playable` and `processing` can coexist. Issue playback access through
  `GET /api/jobs/dubbing/{job_id}/artifacts` after checking ownership.
  Protect **all** playlists, initialization files and segments with renewable
  scoped credentials, not just the top-level URL.

### Publishing rules

1. Use an append-only [HLS EVENT playlist](https://www.rfc-editor.org/rfc/rfc8216)
   with fragmented MP4, H.264 video and AAC dubbed audio initially. Target
   2–4 s segments, independent of VAD, 10 s TTS batches and 12 s DME windows.
   Copy compatible video only with suitable keyframe spacing; otherwise
   transcode once with aligned keyframes. Preserve presentation timestamps,
   orientation and aspect ratio. The existing [streaming session header](../include/pm/video/streaming/session.hpp)
   covers WebRTC signaling and encoded video frames, not an HLS A/V packager.
2. Publish only contiguous, final mixes, including intentional speech gaps.
   Wait for all overlapping DME contributions and placement decisions. Upload
   immutable segments before atomically appending their playlist entries.
   Start playback at the beginning, not the live edge. Tune startup lead to
   measured throughput; if the worker falls behind, buffer or offer full render.
   Never insert untranslated speech or rewrite already played segments.
3. Seek within the published prefix. Seeking beyond it shows “still dubbing”;
   don't skip unpublished intervals or change another viewer's timeline.
   Closing a tab detaches that viewer, not the paid job. Explicit cancellation
   stops new work and records partial availability and actual incurred cost.
4. On restart reconcile the playlist with stored sequence numbers and range
   receipts before resuming. Reuse finished speech and mixes. Mark failures
   explicitly; only seal a complete rendition with `EXT-X-ENDLIST` at EOF.
   Remux the finalized media for MP4 download without another generation.

**Acceptance:** with a deliberately slow final range, play the first dubbed
video segment before completion in a browser and a native player. Verify
sync across cuts, cold start, stalls, reconnect, two simultaneous viewers,
expired access, cross-account denial, worker crash between segment upload
and playlist publication, unsupported share links and final MP4 duration.
Measure time to first playable frame separately from total render time.

## Managed ElevenLabs provider — later track

Keep dubbing **separate** from TTS, voice-change, and live translation. One shared C++ surface for clients; **paid remote job ownership lives on the Tanit CMS**, not in the mobile app or a blocking CLI poll loop.

| Access mode | Remote completion | Client role |
|-------------|-------------------|-------------|
| **Tanit account** (credits) | CMS + **webhooks** (primary), server reconciliation (fallback) | Observer: upload, poll **Tanit job status**, download, mux |
| **BYOK / direct ElevenLabs** | C++ **polls** ElevenLabs; local job persistence | Owner of provider project for that session only |

Do **not** expose account-billed dubbing through generic `/elevenlabs` passthrough. Managed routes enforce `owner_account_id` on every operation.

## Goal

Language dubbing (translation + multi-speaker voice cloning) for **local audio/video** and **public HTTPS URLs**, with **quote → reserve → settle** on the Tanit credit wallet, durable jobs while the app is closed, and no end-user webhook configuration.

## Product boundary (unchanged)

| Capability | Tanit today | Dubbing API |
|------------|-------------|-------------|
| Same-language narration bed | `audio tts-scripted` — **not dubbing** | — |
| Same-language voice swap | `audio voice-change` (STS) | — |
| Live interpretation | `audio translate` | — |
| Transcription only | Scribe batch | Project **prepare** only |
| Dubbed video master | — | **FLAC + VTT** from API; **mux locally** |

See [audio-next-filters.md](../packages/audio.cpp/docs/audio-next-filters.md).

## Upstream API (ElevenLabs project model)

Index: [Dubbing API](https://elevenlabs.io/docs/api-reference/dubbing/llms.txt).

### Endpoints (Tanit gateway calls these with workspace key)

```text
POST   /v1/dubbing/project
GET    /v1/dubbing/project/{project_id}
DELETE /v1/dubbing/project/{project_id}
POST   /v1/dubbing/project/{project_id}/language
GET    /v1/dubbing/project/{project_id}/language/{language_id}
GET    /v1/dubbing/project/{project_id}/language
```

### Provider workflow (Tanit-managed — no shortcuts)

Always:

```text
POST project          → persist project_id + owner before relying on response
POST language (es, voice_settings)
POST language (de, voice_settings)
…                     → languages may be queued while project is still preparing
```

Do **not** use `target_language` on project create when per-target `cloning_strength` matters — `voice_settings` exist only on **language create**.

First language consumes the **minimum charge** prepaid at project creation; each additional language is charged when queued ([help center](https://elevenlabs.io/docs/help-center/product/dubbing/how-much-does-dubbing-cost)).

### Webhooks (single workspace hook for all Tanit customers)

Configure **one** ElevenLabs workspace webhook pointing at CMS:

```text
POST https://<cms-host>/api/webhooks/elevenlabs
```

Events:

- `dubbing_project_ready`
- `dubbing_project_failed`
- `dubbing_language_completed` (carries output URLs)
- `dubbing_language_failed`

Delivery is best-effort and may duplicate — persist events, process idempotently, reconcile on a timer anyway.

### Outputs & video

Language `completed` → `outputs.lossless_audio` (FLAC), `outputs.subtitles` (VTT), URLs ~1h TTL. **No dubbed MP4** in schema. Local mux (see § Video).

### Limits & concurrency

- Source ≤ **3 GiB**; `source_url` or upload.
- Self-serve workspace: **~3 concurrent** dubbing jobs; Enterprise higher — Tanit needs **gateway admission control** on shared workspace credentials.

### Pricing (upstream COGS — verify in Phase 0)

Per **source minute × target language** (not wall clock):

| Model | API list (USD/min/lang) | Notes |
|-------|-------------------------|--------|
| `dubbing_v1` | ~$0.33 (watermarked) / ~$0.50 | **Watermark:** not confirmed on project create API — do not expose until verified |
| `dubbing_v2` | ~$2.20 | Default product tier “Professional” |

**Rounding:** docs do not fix `ceil(duration/60)` — measure in integration tests; quote/settle using the same function as ElevenLabs invoices.

Example (10 min × 2 langs, v2): **$44** upstream → at **25%** Tanit markup on COGS: **$55** retail credits (1 credit ≈ $1 service balance per [usage prices](../pm-pics/server/src/products/ecommerce/usage/prices.ts) pattern).

## Architecture

```text
                    ┌─────────────────────────────────────────┐
                    │  pm-pics CMS (tanit-dubbing product)      │
                    │  • Job registry (Postgres)                │
                    │  • Webhook ingest + idempotent worker     │
                    │  • Reconciliation (PgBoss, 60–120s)       │
                    │  • Credit reserve / settle (ledger)       │
                    │  • Staged upload URLs / source_url policy │
                    │  • Admission control (workspace concurrency)│
                    └───────────────┬─────────────────────────┘
                                    │ xi-api-key (server only)
                                    ▼
                    ┌─────────────────────────────────────────┐
                    │  ElevenLabs Dubbing API                   │
                    └─────────────────────────────────────────┘

  Clients (CLI / desktop / Android)
       │ Bearer (Zitadel) — never xi-api-key on account path
       ▼
  POST/GET /api/jobs/dubbing/…  (CMS)
       │
       └──► pm::dubbing::TanitDubbingProvider
                 upload / download / mux / local transcode
```

### Responsibility split

| Concern | Owner |
|---------|--------|
| AuthN/Z | CMS + existing Zitadel middleware |
| Quote & credit **reserve** | CMS (`ecommerce` usage / transactions — **not** client-reported) |
| ElevenLabs project create, `reference`, `webhook_ids` | CMS |
| Webhook verify (HMAC), event store, job state | CMS |
| Provider reconciliation | CMS worker |
| Per-user project isolation | CMS (deny cross-tenant GET/DELETE) |
| Block raw `/elevenlabs/v1/dubbing/*` for account keys | LiteLLM `custom_auth` gateway |
| Upload/download, FLAC→codec, ffmpeg mux | Shared C++ + host |
| Progress UI, notifications | Host |
| `litellm_spendlogs` | **Reporting mirror** of settled ledger rows — not financial source of truth |

### Polling matrix

| Actor | Polls what |
|-------|------------|
| CMS worker | ElevenLabs project/language when webhook missing or job stale |
| Client (account) | **CMS** `GET /api/jobs/dubbing/{id}` only (`poll_after_ms` in body) |
| Client (BYOK) | ElevenLabs directly via `ElevenLabsDubbingProvider` |
| User | Never ElevenLabs; never configures webhooks |

## Security — shared workspace isolation (P0)

All Tanit customers share one ElevenLabs workspace API key server-side. Passthrough would let any bearer call any `project_id`.

Every managed operation must satisfy:

```text
authenticated_account_id == job.owner_account_id
```

- No workspace-wide project list for users.
- Artifact download URLs issued only after CMS auth check (short-lived Tanit URLs or proxied streaming), not raw ElevenLabs signed URLs in API responses to clients if avoidable.
- Redact signed URLs and credentials from logs.

## Billing state machine (independent of generation state)

Use **persistent ledger** ([`recordUsage` / operations](../pm-pics/server/src/products/ecommerce/usage/record.ts), `public.transactions` / `litellm-credits` wallet as today for LLM credits). **`litellm_spendlogs` alone is insufficient.**

| Event | Accounting |
|-------|----------------|
| User confirms quote | **Reserve** credits (hold) |
| Project created upstream | Record first-language commitment |
| Each additional language queued | Reserve/commit per language |
| Project preparation fails | Release/refund per provider rules |
| Additional language fails | Refund that language |
| First language fails | Keep prepaid entitlement on project; retry without new generation charge |
| Language completes | **Settle** corresponding hold |
| Download / re-download | No new generation charge |
| User stops waiting (cancel observe) | **No** automatic refund of running dub |
| Delete project upstream | Does not refund running generation |

**Quote before submit (P0):** For local files, **probe duration** (ffprobe / shared media probe) before reserve. For `source_url`, require staged copy + probe on CMS, or reject until duration known — creation charge fires at project create, not after prepare.

**Idempotency:** Client sends `Idempotency-Key`; CMS persists submission intent **before** upstream `POST project`. Store Tanit `job_id` in ElevenLabs `reference` (metadata, **not** provider idempotency). On ambiguous POST failure → `submission_unknown`; reconcile by `reference` before second create (avoid double charge).

## CMS product: `tanit-dubbing` (pm-pics)

Wire as optional product in [products.json](../../pm-pics/server/config/products.json) (default **`enabled: false`** until migrations + webhook secret exist):

```json
{
  "name": "tanit-dubbing",
  "enabled": false,
  "workers": 1,
  "deps": [
    "tanit",
    "ai-gateway-litellm",
    "ecommerce",
    "storage"
  ]
}
```

Register in [registry.ts](../../pm-pics/server/src/products/registry.ts) (`PRODUCT_IMPORTS` / `DubbingProduct` or `TanitDubbingProduct`) — same pattern as [billing-play](../../pm-pics/server/src/products/billing-play/index.ts). [index.ts](../../pm-pics/server/src/products/index.ts) needs no change beyond registry (routes via `registerProductRoutes` at CMS boot).

### HTTP API (CMS)

Prefix: **`/api/jobs/dubbing`** (OpenAPI under tag `Dubbing`). Reusable shape later for other async AI jobs.

| Method | Path | Purpose |
|--------|------|---------|
| `POST` | `/api/jobs/dubbing/quote` | Duration + languages + model → credits estimate (no upstream call) |
| `POST` | `/api/jobs/dubbing` | Idempotent create; returns `job_id`, accepted; async submit |
| `GET` | `/api/jobs/dubbing` | List caller’s jobs (cursor) |
| `GET` | `/api/jobs/dubbing/{job_id}` | Status + targets + `poll_after_ms` |
| `POST` | `/api/jobs/dubbing/{job_id}/retry` | Retry failed language on same project |
| `POST` | `/api/jobs/dubbing/{job_id}/cancel` | Cancel **observation**; optional upstream delete policy |
| `GET` | `/api/jobs/dubbing/{job_id}/artifacts` | Tanit-scoped download descriptors |
| `POST` | `/api/webhooks/elevenlabs` | **Public** HMAC webhook (no user JWT) |

Example status payload:

```json
{
  "job_id": "dub_123",
  "type": "dubbing",
  "status": "processing",
  "model": "dubbing_v2",
  "source_duration_s": 185.4,
  "targets": [
    { "language": "es", "status": "completed", "artifacts": ["audio", "subtitles"] },
    { "language": "de", "status": "processing" }
  ],
  "billing": { "currency": "USD", "status": "reserved" },
  "poll_after_ms": 15000
}
```

### Persistence (Postgres — new migration)

Suggested tables (names negotiable in implementation):

- `dubbing_jobs` — `id`, `owner_user_id`, `idempotency_key`, `reference`, `elevenlabs_project_id`, `status`, `model`, `source_duration_s`, `source_kind`, `staged_object_key`, `billing_state`, `created_at`, `updated_at`
- `dubbing_job_targets` — `job_id`, `language`, `elevenlabs_language_id`, `status`, `cloning_strength`, `output_revision`, `revision`, warnings JSON
- `dubbing_webhook_events` — raw payload hash, processed_at, job_id (dedupe)
- Link `operation_id` to [usage operations](../pm-pics/server/src/products/ecommerce/usage/db-usage-pg.ts) for ledger lines (`kind`: `dubbing_v2_minute`, etc.)

### Workers

Use existing [PgBoss / server-tasks](../../pm-pics/server/src/server-tasks.ts) — no new Redis/Rabbit/Celery.

- **submit-dubbing-job** — create project + languages, attach `webhook_ids`
- **process-dubbing-webhook** — async from webhook handler
- **reconcile-dubbing-jobs** — every 60–120s for active jobs; refresh expired output URLs into job row metadata

Webhook handler: verify signature → insert event → **200 OK** immediately.

Safeguards: out-of-order events; event before `project_id` persisted; never regress `completed` → `processing`; idempotent settlement.

### Uploads

Avoid buffering multi-GB multipart in Node. Prefer:

- Client → CMS **staged upload** ([storage](../../pm-pics/server/src/products/storage)) → CMS passes `file` stream to ElevenLabs or reuses signed internal URL if provider accepts fetch from Tanit-only URL.

`source_url` only for **public** URLs ElevenLabs can fetch; for mux, client or CMS must still retain **local original video** (provider fetch does not give client a copy).

### LiteLLM / dev_config.yaml

- Add aliases `tanit-dubbing-v2` in [dev_config.yaml](../systems/litellm/config/dev_config.yaml) for **dashboards only**.
- Extend [custom_auth.py](../systems/litellm/custom_auth.py) `_ElevenLabsGateway` to **reject** account JWT on `/elevenlabs/v1/dubbing/` (managed path only).
- Optional: append mirrored spend to `litellm_spendlogs` **after** CMS settlement for analytics — not for billing.

## Shared C++ (`pm::dubbing`)

**Location:** `packages/video.cpp/include/pm/video/dubbing/` and `packages/video.cpp/src/dubbing/`  
**Namespace:** `pm::dubbing`

### API (fundamental operations + convenience `run`)

```cpp
enum class ElevenLabsModel { V1, V2 }; // provider-specific, not a universal model

struct JobId { std::string value; };

struct DubbingTarget {
  std::string language;           // BCP-47
  std::optional<int> cloning_strength; // 0-10, default 7
};

struct DubbingRequest {
  DubbingSource source;             // LocalFile | HttpUrl
  std::optional<std::string> source_language;
  ProviderOptions options; // PipelineOptions | TanitOptions | ElevenLabsOptions
  std::vector<DubbingTarget> targets;
  std::vector<std::string> keyterms;
  std::optional<std::string> client_reference;
};

struct DubbingProvider {
  ProviderCapabilities capabilities;
  std::function<Result<DubbingQuote>(const DubbingRequest&)> quote;
  std::function<Result<JobId>(const ConfirmedRequest&, Operation&)> submit;
  std::function<Result<DubbingJob>(const JobId&)> status;
  std::function<Result<DubbingArtifacts>(const JobId&, const DubbingOutputPolicy&, Operation&)> download;
  std::function<Result<void>(const JobId&)> cancel;
};
Result<DubbingJob> wait(const DubbingProvider&, const JobId&, Operation&);
Result<DubbingJobReceipt> run(const DubbingProvider&, const ConfirmedRequest&,
                              const DubbingOutputPolicy&, Operation&);
```

### Providers

```text
PipelineDubbingProvider  → local stages, checkpointed artifacts; default
TanitDubbingProvider     → CMS /api/jobs/dubbing/*
ElevenLabsDubbingProvider → direct REST + polling + local sqlite/json job file (BYOK)
```

Bind credentials and adapters at construction. Validate capabilities (languages,
cloning, locality, detach, cancellation) before accepting a request. A confirmed
request binds the immutable plan, quote and idempotency key. Local-only stages
report no provider spend; cloud stages require explicit approval. `download`
materializes local or remote artifacts without submitting work. `wait` stops
observing on cancellation; explicit `cancel` requests execution stop only if
supported. Local resume reloads checkpoints; detach requires a surviving worker.

Typed warnings (`voices_not_permitted`, …) + preserve unknown JSON fields.

**Artifacts:** map **per target language** (`std::map<std::string, LanguageArtifacts>`), not single `DubbingArtifact`.

**RAII:** destroying a C++ handle **does not** delete paid remote projects.

### Job lifecycle (client-visible)

Distinguish:

1. Remote generation completed (CMS/ElevenLabs)
2. Artifact downloaded to device
3. Local transcode / mux completed
4. Registered in Tanit library / file-actions

Mux failure must **not** trigger another paid generation. **Partial success** valid: download completed languages while retrying failed ones.

### `stale` language targets

If `status == stale` and `output_revision < revision`, do not treat outputs as current; call regenerate flow (enterprise) or **retry** language via CMS.

## Video mux (host)

```bash
ffmpeg -i original.mp4 -i dubbed.flac \
  -map 0:v:0 -map 1:a:0 \
  -c:v copy -c:a aac -b:a 192k \
  dubbed.es.mp4
```

| Feature | Priority |
|---------|----------|
| Replace primary audio | P0 |
| Duration validation (avoid blind `-shortest`) | P0 |
| Preserve rotation / aspect | P0 |
| Keep original as second track | P1 |
| Embed VTT / mov_text | P1 |
| Audio track language metadata | P1 |
| Multiple dubbed tracks in one file | P2 |

URL sources: user must have **local original** for mux even when ElevenLabs ingested via URL.

## Radar only: highlight clips and optional lip-sync

Two independent, opt-in video operations. Neither blocks the normal dub or
progressive HLS playback. No implementation or pricing commitment.

- [HeyGen AI Clipping](https://developers.heygen.com/docs/ai-clipping)
  (`POST /v3/ai-clipping`) selects and reframes highlights from a public
  HTTPS video or uploaded asset. For shorts, request clean clips
  (`captions: false`), review the returned MP4s and dub only selected clips.
  Treat each edit as a new timeline; don't assume original cue offsets survive.
  A TikTok share page still needs authorized media resolution.
- [HeyGen Lipsync](https://developers.heygen.com/docs/reference/create-lipsync)
  (`POST /v3/lipsyncs`) accepts existing video **and our own replacement
  audio**. Compare `speed` and `precision` on a consenting single speaker.
  After dialogue placement, supply the aligned target voice track including
  pauses, disable dynamic duration and verify frame timing before remuxing
  the returned picture with Tanit's final music/effects/dialogue mix.
  [Sync Labs](https://sync.so/docs/developer-guides/sync-mode) is a second
  candidate; test duration mismatch explicitly rather than trimming or looping.

If pursued, quote and track each asynchronous pass separately. Publish the
lip-synced version as a new rendition per language, never overwrite streamed
segments. Keep the ordinary dub if faces, cuts or timing fail review.

## Later CLI: full generation

```bash
# Blocking (explicit account provider)
tanit-cli video dubbing run input.mp4 --target-lang es --dst output.mp4 --provider tanit

# Detached
tanit-cli video dubbing run input.mp4 --provider tanit --target-lang es --target-lang de --detach --json

tanit-cli jobs list --type dubbing
tanit-cli jobs status dub_123
tanit-cli jobs wait dub_123
tanit-cli jobs download dub_123 --dst ./output/
tanit-cli jobs retry dub_123 --target-lang de
```

BYOK:

```bash
tanit-cli audio dub take.wav --target-lang fr --provider elevenlabs --api-key ...
```

Multi-target output layout:

```text
output/
  input.es.mp4
  input.es.flac
  input.es.vtt
  input.de.mp4
  …
  input.dubbing.json
```

Wire in [pm_image_cmd_audio.cpp](../src/cli/pm_image_cmd_audio.cpp) / [pm_image_cmd_video.cpp](../src/cli/pm_image_cmd_video.cpp).

## Android

- **No** foreground service while ElevenLabs/CMS processes remotely — only for upload, download, mux ([API 35+ FGS limits](https://developer.android.com)).
- Poll **Tanit job** via JNI/`TanitAccount` CMS base URL.
- UI: quote sheet (credits, not raw USD), quality tier (v1 economy / v2 professional), cloning strength, subtitles toggle; copy: “You can close Tanit while your dub is being generated.”
- Active job in **file-actions / library** infrastructure; `PurchaseGate` **CREDITS**.
- Surface `voices_not_permitted` and rights/consent copy.

JNI: thin `NativeAudio.dubSubmit` / `dubStatus` / `dubDownload` — no Kotlin orchestration of ElevenLabs.

## General async job contract (future)

Same CMS patterns can later cover long transcription, video gen, batch image ops. Standardize now on job id, owner, status, artifacts, billing holds, `poll_after_ms`, idempotency — not a universal workflow engine.

## Open questions (Phase 0)

- [ ] Paid API smoke: webhook payload fixtures, billing rounding, ambiguous POST recovery
- [ ] v1 watermark parameter on project API
- [ ] Staged upload size limits vs 3 GiB
- [ ] Credit `kind` tariff rows in usage `prices.ts` vs `litellm-credits` transaction writes
- [ ] Whether artifact bytes live in storage product vs client-only download from refreshed EL URLs

## Remote-provider phases (after the local vertical)

| Phase | Deliverable |
|-------|-------------|
| **0** | API smoke tests, billing measurements, webhook fixtures, probe quote accuracy |
| **1** | C++ `ElevenLabsDubbingProvider`, BYOK CLI, local resumable job files |
| **2** | CMS product `tanit-dubbing`: schema, quote/reserve/settle, job CRUD, block EL passthrough |
| **3** | Webhook endpoint + reconciliation worker + admission control |
| **4** | `TanitDubbingProvider`, account CLI, download/mux, multi-language artifacts |
| **5** | Android UI + notifications + file-actions |
| **6** | Agent tool `dub_media`, xblox, batch |

Pre-production tests: crash during submit, duplicate webhooks, missing webhooks, insufficient credits, concurrent submits, expired URLs, partial language failure, failed download, offline phone.

## References

- ElevenLabs: [create project](https://elevenlabs.io/docs/api-reference/dubbing/create-project), [create language](https://elevenlabs.io/docs/api-reference/dubbing/language-targets/create-language-target), [get language](https://elevenlabs.io/docs/api-reference/dubbing/language-targets/get-language-target), [pricing FAQ](https://elevenlabs.io/docs/help-center/product/dubbing/how-much-does-dubbing-cost)
- pixlwiz: [dev_config.yaml](../systems/litellm/config/dev_config.yaml), [custom_auth.py](../systems/litellm/custom_auth.py), [audio-next-filters.md](../packages/audio.cpp/docs/audio-next-filters.md)
- pm-pics: [products.json](../../pm-pics/server/config/products.json), [registry.ts](../../pm-pics/server/src/products/registry.ts), [usage/record.ts](../../pm-pics/server/src/products/ecommerce/usage/record.ts), [server-tasks.ts](../../pm-pics/server/src/server-tasks.ts)

## Conversation - Chat-GPT

At **$132 per hour of source material, per language**, ElevenLabs Dubbing v2 is difficult to justify as a mainstream Tanit feature. Translating a one-hour podcast into five languages would cost $660 before our markup.

Given the audio infrastructure we already have in Tanit, building our own dubbing pipeline looks particularly attractive.

## **1. Cheaper dubbing APIs**

Current published API prices, in USD, per source minute and target language:

| Provider            | Per minute       | Per hour         | Features                               |
| ------------------- | ---------------- | ---------------- | -------------------------------------- |
| ElevenLabs v2       | $2.20            | $132.00          | Voice and emotion preservation         |
| HeyGen Precision    | $1.50            | $90.00           | Precision lip-sync                     |
| HeyGen Speed        | $0.81            | $48.60           | Lip-sync                               |
| HeyGen Audio Only   | $0.57            | $34.20           | No lip-sync                            |
| ElevenLabs v1       | $0.50            | $30.00           | No watermark                           |
| ElevenLabs v1       | $0.33            | $19.80           | Watermarked                            |
| Audo AI             | $0.25            | $15.00           | Dubbing, background audio preservation |
| **Own pipeline**    | **\~$0.02–0.10** | **\~$1.20–6.00** | Depending on speech engine             |
| Own pipeline, local | Hardware cost    | Hardware cost    | Offline, private                       |



[image](https://www.google.com/s2/favicons?domain=https://elevenlabs.io\&sz=32)

ElevenLabs+2

&#x20;Own-pipeline figures are preliminary engineering estimates, not measured prices.



### **Cost of dubbing a 60-minute video**

One target language

ElevenLabs v2

$132.00

HeyGen Precision

$90.00

HeyGen Speed

$48.60

HeyGen Audio Only

$34.20

ElevenLabs v1

$30.00

Audo AI

$15.00

Tanit pipeline (estimate)

$3.00

**Audo is worth testing immediately** as a turnkey alternative. It advertises REST API access, translated subtitles, isolated voice tracks, timing JSON, preservation of music and sound effects, and video stream passthrough. Its advertised limit is ten hours and 10 GB.&#x20;

[image](https://www.google.com/s2/favicons?domain=https://audo.ai\&sz=32)

Audo



- [Audo dubbing API](https://audo.ai/ai-dubbing?utm_source=chatgpt.com)
- [Audo API documentation](https://audo.ai/docs?utm_source=chatgpt.com)
- [HeyGen API pricing](https://help.heygen.com/en/articles/10060327-heygen-api-pricing-credits-explained?utm_source=chatgpt.com)

But the more interesting option for us is below.

## **2. Our own dubbing pipeline**

We already have a substantial portion of the required infrastructure:

- Whisper.cpp and Scribe transcription.
- LLM access through LiteLLM.
- TTS and voice cloning.
- Scripted voiceovers.
- Audio processing, mixing and resampling.
- Video processing and subtitle generation.
- Paired desktop devices for heavier processing.

Dubbing is essentially another orchestration layer over these capabilities.

The genuinely new parts are speaker-aware translation, automatic voice reference selection, timing correction and background audio separation.

## **3. Cost using individual APIs**

Assuming a speech-heavy 60-minute recording, approximately 54,000 translated characters, one target language:

| Component                     | Engine                  | Cost         |
| ----------------------------- | ----------------------- | ------------ |
| Transcription                 | Local Whisper.cpp       | $0 API       |
| Transcription alternative     | ElevenLabs Scribe       | $0.20        |
| Translation                   | Small cloud LLM         | \~$0.05–0.20 |
| Speech generation             | Chatterbox via fal.ai   | $1.35        |
| Speech generation alternative | ElevenLabs Flash        | $2.16        |
| Speech generation alternative | ElevenLabs Multilingual | $4.32        |
| Background separation         | Local Demucs            | $0 API       |
| Timing and mixing             | Local audio.cpp         | $0 API       |
| Video mux                     | Local FFmpeg            | $0 API       |

The published Chatterbox price is $0.025 per 1,000 characters, while ElevenLabs Flash and Multilingual cost $0.04 and $0.08 respectively.&#x20;

[image](https://www.google.com/s2/favicons?domain=https://fal.ai\&sz=32)

Fal+1



### **Hybrid dubbing cost calculator**

Source duration

**60 min**

Target languages

**1**

Characters per source minute

**900**

Speech engine

Chatterbox — voice cloning

ElevenLabs Flash

ElevenLabs Multilingual

Local TTS / cloning

Own pipeline

# **$1.65**

ElevenLabs Dubbing v2

# **$132.00**

Cost reduction

# **98.8%**

Cost per source min / language

# **$0.028**

Estimates include shared cloud transcription and translation. Excludes GPU costs, separate voice enrollment fees, regeneration, storage, bandwidth and taxes.

Another major advantage: **transcription, speaker identification and audio separation are performed only once**, regardless of the number of target languages.

## **4. Local voice cloning models**

These are particularly interesting for our paired desktop architecture.

| Model                                                                          | Voice cloning | Languages    | License                   | Recommendation               |
| ------------------------------------------------------------------------------ | ------------- | ------------ | ------------------------- | ---------------------------- |
| [Chatterbox](https://github.com/resemble-ai/chatterbox?utm_source=chatgpt.com) | Zero-shot     | 23+          | MIT                       | First candidate              |
| [Qwen3-TTS](https://github.com/QwenLM/Qwen3-TTS?utm_source=chatgpt.com)        | Zero-shot     | 10           | Apache 2.0                | Strong alternative           |
| [CosyVoice](https://github.com/FunAudioLLM/CosyVoice?utm_source=chatgpt.com)   | Cross-lingual | Multilingual | Apache 2.0                | Worth benchmarking           |
| Kokoro                                                                         | Preset voices | Multilingual | Apache 2.0                | Lightweight economy mode     |
| XTTS v2                                                                        | Zero-shot     | 17           | Restrictive model license | Avoid for commercial default |

[image](https://www.google.com/s2/favicons?domain=https://github.com\&sz=32)

GitHub+3

I would start with **Chatterbox via fal.ai**, then make local inference an interchangeable backend. This avoids spending weeks getting GPU inference and model distribution right before validating the actual dubbing pipeline.

## **5. Reference implementations**

There is quite a bit of existing work we can learn from.

[**VideoLingo**](https://github.com/Huanshere/VideoLingo?utm_source=chatgpt.com)

Particularly relevant for context-aware translation, segmentation, subtitle generation and timing-aware dubbing.

Study the translation and duration-fitting algorithms.

[**SoniTranslate**](https://github.com/R3gm/SoniTranslate?utm_source=chatgpt.com)

Multi-speaker synchronized video translation, voice assignment and voice conversion.

Study speaker handling and audio assembly.

[**Prosodia**](https://github.com/trananh1992/ai-video-dubbing-pipeline?utm_source=chatgpt.com)

Local Whisper, diarization, LLM translation and voice cloning with duration control.

Study the persistent pipeline and adaptive timing.

[**Demucs**](https://github.com/facebookresearch/demucs?utm_source=chatgpt.com)

Vocal separation from music and accompaniment.

Candidate for preserving the background track, although film dialogue separation needs additional testing.

[image](https://www.google.com/s2/favicons?domain=https://github.com\&sz=32)

GitHub+3

## **6. The difficult part: timing**

Translation changes the duration of speech significantly. Simply replacing each sentence with translated TTS is not sufficient.

Translations are fitted to the available speaking windows without unintentionally overlapping the next speaker.

Suggested correction order:

1. Ask the LLM to translate within the available duration, preserving meaning.
2. Generate speech.
3. Measure actual generated duration.
4. Use nearby silence where available.
5. Apply moderate pitch-preserving time stretching.
6. If it still doesn't fit, shorten the translation and regenerate that segment.

This also gives us something the turnkey APIs don't necessarily provide: **the ability to edit and regenerate individual segments cheaply.**

A persistent intermediate format would be useful:

```
{
  "id": 42,
  "speaker": "speaker_02",
  "start_ms": 12500,
  "end_ms": 16800,
  "source": "We need to replace the bearings.",
  "translation": "Tenemos que cambiar los rodamientos.",
  "voice_ref": "speakers/02.wav",
  "audio": "segments/es/0042.wav",
  "generated_duration_ms": 3900
}
```

The intermediate project should be editable and reusable across providers and languages.

## **7. Product offering for Tanit**

I would expose quality and processing modes rather than presenting users with a long list of AI providers.

| Mode         | Technology                 | Estimated upstream/min | Availability             |
| ------------ | -------------------------- | ---------------------- | ------------------------ |
| Offline      | Local ASR, LLM, TTS        | Hardware only          | Desktop / paired desktop |
| Economy      | ASR + LLM + preset TTS     | $0.01–0.03             | Mobile and desktop       |
| Voice match  | ASR + LLM + Chatterbox     | $0.03–0.06             | Mobile and desktop       |
| Studio       | Own pipeline + premium TTS | $0.05–0.10             | Mobile and desktop       |
| Professional | ElevenLabs Dubbing v2      | $2.20                  | Premium credits          |
| Lip-sync     | HeyGen                     | $0.81–1.50             | Premium credits          |

The paired desktop option is particularly attractive. Android users can submit dubbing jobs to their own computer, leave it processing, and retrieve the finished artifacts later through the mesh.

## **8. Suggested implementation direction**

```
packages/audio.cpp/src/dubbing/
    dubbing.hpp
    project.cpp
    pipeline.cpp
    segmentation.cpp
    translation.cpp
    speaker_refs.cpp
    timing.cpp
    assembly.cpp

    providers/
        elevenlabs.cpp
        audo.cpp
        pipeline_provider.cpp
```

Keep individual ASR, TTS, translation and DSP implementations in their existing packages. The dubbing module should orchestrate them, not duplicate them.

For the first release, I would implement:

- Single-speaker dubbing with translated subtitles.
- Multi-speaker dubbing and voice assignment.
- Chatterbox reference-based cloning.
- Background music preservation.
- Local desktop execution.

In parallel, test Audo as a fallback for users who want a turnkey cloud solution.

**I'd make our own pipeline the primary product and ElevenLabs Dubbing v2 an optional premium provider.** Apart from the potential 90–99% cost savings, we gain editable translations, selective regeneration, offline processing and control over the entire workflow.

The main uncertainty is output quality, especially overlapping speech, emotion preservation and background separation. The estimated savings are based on component pricing, not an end-to-end benchmark. We should compare the same three recordings — a tutorial, a multi-speaker podcast and a film scene — across the candidate engines before committing.
