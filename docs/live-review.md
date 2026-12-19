# Tanit · GPT-Live WebRTC review

**Recommendation** — Keep one peer connection, a send-only H.264 track negotiated up front, bidirectional Opus and `oai-events`. The current marker test can pass with zero assistant text. Fix that test, source isolation, encoder ownership and shutdown before using it as a release check.

Line numbers refer to the 1,230-line Windows implementation supplied with the CLI excerpt. I compiled selected original C++ functions on Linux, using small test doubles for events, capture, RTP messages and Media Foundation. The live service, Windows capture, actual encoder and the installed libdatachannel build still need an end-to-end run. No project source was changed.

## 1. Make the vision check meaningful

**Lines 645–668, 938–954, 1090–1101 and 1172–1200.** The default startup text contains the answer. The later instruction supplies it again, including when a custom prompt was given or video is off. The detector scans the serialized event and mixes both transcript streams into one string. A configuration echo, the caller saying the code, or a reply based on the prompt can all satisfy the test. The exit code is also zero when no match was seen.

| Isolated input to the supplied logic | Observed result |
|---|---|
| A synthetic `session.started` containing the expected code in startup history | Match with zero assistant bytes |
| Only a caller transcript containing the code | Match |
| Prefix from the caller, digits from the assistant | Match |
| SDP answer with H.264 on a nonzero port and `a=inactive` | `answer_video=true` |

### Proposed smoke test

1. Restrict the test to marker mode. Generate a fresh six-digit code per challenge, render it in the chosen window and compare locally. Keep it out of prompts, events, window titles, visible console output and microphone input.
2. Wait for `session.started`, a usable video direction and a new decodable keyframe submitted for this source. Ask once, “Read the six digits on the display in order. If you cannot see them, say so.” A local send establishes only that transmission was attempted.
3. Match only `session.output_transcript.delta` for the current challenge. Keep a bounded buffer across fragments. Normalize spoken digits and separators without accepting arbitrary substrings. Store user and assistant text separately with `start_ms` and `end_ms`.
4. Rotate the number twice on the same connection. While off, generate a different, unseen code. A claim to see the current display while off fails the control. Resume with another fresh code. Report a timeout or mismatch as nonzero for marker mode. Preserve the final result in status.

Outside marker mode, honor the caller’s prompt and remove all test instructions. Send factual sharing changes via `session.thinking.append`. Use `session.instructions.append` for behavior, for example “Sharing has stopped. Treat earlier images as history. Tell the caller you have no current view if asked.” Give each update its own `event_id` and use `delegation_id: null`. Match acknowledgments via `client_event_id`. Earlier frames can remain in context. Acknowledgment alone cannot prove visual recognition.

[OpenAI video sharing](https://developers.openai.com/api/docs/guides/voice-webrtc?api=live#share-video) · [Session events and transcripts](https://developers.openai.com/api/docs/guides/live-conversations) · [SDP answer directions](https://www.rfc-editor.org/rfc/rfc3264.html#section-6.1)

## 2. Prevent accidental sharing

**Lines 786–819, 991–1027, 1062–1087 and 1124–1169.** The last frame survives detach. I queued frame 42 from A, switched to B and delayed B’s first callback. The consumer retrieved frame 42 under B’s label. A failed switch left `video_on=true`, no source, A’s label and the same pending frame. This can transmit content the user believes they stopped sharing.

- Track requested input, negotiated capability and actual delivery separately. Check the answer’s video MID, effective direction, port and H.264 payload mapping. With a send-only offer expect a receiving answer. Keep voice working if video is unavailable and surface the video error.
- Before a switch, block new video sends, advance a generation counter and invalidate pending frames. Stop the old source outside the frame lock. Capture the generation by value in each callback. Reject stale generations on enqueue and immediately before sending. Synchronize that last check with the stop acknowledgment.
- Flush or recreate the encoder even at identical dimensions on a source change. Start the new generation with an independently decodable frame. Mark it live only after a fresh frame from that source goes out. On failure report off or failed, clear the device label and notify Live. Detect ended or stalled capture.
- Check for compatible row layout and buffer length before converting. Surface unsupported formats. At present a bad stride or truncated buffer can be read past its end, while unsupported formats and many encode errors silently stop video.

**Lines 49–108, 672–719 and 1054–1064.** A single command file serves every session. Startup deletes it after publishing active status. A second command can overwrite a pending stop or arrive between read and remove. The CLI reports success even if writing failed. Use Tanit’s existing activity IPC with a session ID, a command ID and an acknowledgment of the applied state. Make stop take precedence. No active session, missing input and a failed switch should return useful errors. Guard `is_object()` before `print_status` calls `.value()` and validate field types. A missing or malformed file currently returns null and can throw. [JSON value access](https://json.nlohmann.me/api/basic_json/value/)

**CLI and lines 122–139, 746–776.** The Live wrapper can replace an explicit mic choice with desktop when a desktop device is present. Resolve explicit sources first, and infer desktop only if the source was omitted. An explicit device miss picked the default mic in the test. Prefer a stable device ID, reject ambiguous or missing explicit choices, and reserve default fallback for an omitted choice or an agreed policy. Check whether `SourceHost` excludes Tanit’s own speaker from loopback. Otherwise desktop or mix can feed the assistant back even with headphones. [Windows loopback](https://learn.microsoft.com/en-us/windows/win32/coreaudio/loopback-recording) · [Process exclusion](https://learn.microsoft.com/en-us/samples/microsoft/windows-classic-samples/applicationloopbackaudio-sample/)

## 3. Fix the H.264 encoder

**Lines 404–458.** On the caller-allocated single-buffer path, `MFCreateMemoryBuffer` and `ConvertToContiguousBuffer` each supply an owned reference. Even when the pointers are equal, both references must be released. The guard at line 453 skips the original one.

```diff
- if (out_buffer && out_buffer != locked)
+ if (out_buffer)
      out_buffer->Release();
```

This is the narrow fix on the existing success path. Prefer separate `ComPtr` owners plus a scope guard that unlocks on every successful lock, including zero-length samples and exceptions. Keep one owner for a caller-supplied sample when `out.pSample` aliases it.

| Probe using a reference-counting mock | Supplied loop | After isolated changes |
|---|---:|---:|
| Unreleased buffer references after 100 single-buffer outputs | 100 | 0 |
| Pending samples when two outputs were available | 1 | 0 |
| Outstanding locks for one successful zero-length lock | 1 | 0 |

These are ownership and control-flow tests. The actual memory slope depends on the selected transform and its allocation size.

- `MFT_OUTPUT_STATUS_SAMPLE_READY` belongs to `GetOutputStatus`. In `ProcessOutput`, inspect `out.dwStatus` for `MFT_OUTPUT_DATA_BUFFER_INCOMPLETE` and pump until `MF_E_TRANSFORM_NEED_MORE_INPUT`. Handle `MF_E_TRANSFORM_STREAM_CHANGE` before the general failure branch. Reconfigure and refresh output requirements.
- On `MF_E_NOTACCEPTING`, drain pending output and retry the same input with the same timestamp. Preserve distinct coded pictures and their presentation timestamps. Avoid combining different frames into one packetized access unit.
- Check allocation, lock, sample, type and conversion results. A failed allocation currently breaks to success, and the caller discards `enc_err` during encoding. Surface the HRESULT, rate-limit retries and expose a failed video state.
- At startup, resume, a source change or a picture-loss request, force decoder refresh and verify SPS/PPS plus IDR in-band. Check the keyframe request result. The current frame-count trigger and NACK responder alone do not ensure recovery. Use the negotiated bitstream format. The byte-prefix heuristic mistook an already length-prefixed 256-byte NAL for Annex B and emitted a 257-byte payload in a test. That case matters only if such input can reach this transform path.

[Buffer ownership](https://learn.microsoft.com/en-us/windows/win32/api/mfobjects/nf-mfobjects-imfsample-converttocontiguousbuffer) · [Allocation](https://learn.microsoft.com/en-us/windows/win32/api/mfapi/nf-mfapi-mfcreatememorybuffer) · [ProcessOutput](https://learn.microsoft.com/en-us/windows/win32/api/mftransform/nf-mftransform-imftransform-processoutput) · [ProcessInput](https://learn.microsoft.com/en-us/windows/win32/api/mftransform/nf-mftransform-imftransform-processinput) · [WebRTC H.264](https://www.rfc-editor.org/rfc/rfc7742.html#section-6.2) · [Decoder refresh](https://www.rfc-editor.org/rfc/rfc6184.html#section-8.5.1)

## 4. Give one thread ownership of session state

**Lines 878–915, 989–1037, 1057–1104 and 1179–1200.** The HTTP response supplies a session ID. The event callback writes the same string while the banner and status publisher can read it outside the lock. Copy the HTTP ID once as immutable state, compare the event ID, and dispatch callback events to one owner. Avoid holding `event_mu` across a potentially blocking send or console output. Callbacks capture stack references whose lifetimes can end before the peer is destroyed. Use owned callback state and stop callbacks before releasing dependent resources.

| Phase | Required behavior |
|---|---|
| Connecting | Enforce timeouts for ICE and `session.started`. Check the ignored gather result. Make the HTTP transfer cancelable. Publish connecting until the session actually starts. |
| Active | Handle peer failure, data-channel loss, capture failure and remote `session.closed`. The current `stop` flag is never set. With no deadline the process can keep capturing after the remote session ends. Recoverable command errors should stay local to that command. |
| Closing | Stop new work and video capture. Send `session.close` once if active. Keep the peer, data channel and event receiver alive for `session.closed` or a bounded wait. The OpenAI example uses 15 seconds. Do not send a second close if the server already ended the session. |
| Finished | Persist the final reason and `usage.seconds` once. Usage updates are cumulative. If the channel dies first, record unconfirmed finalization. Preserve the final status, including marker result and error, instead of overwriting it with two fields. Distinguish cancellation, normal completion and failure in exit codes. |

Release the encoder, audio objects and peer before `CoUninitialize`. The current local encoder destructor can call Media Foundation afterward. Declare a COM scope guard first so it is destroyed last. In `MarkerWindow` a failed window creation can leave the worker in `GetMessageW` with no window to close. Signal failure and exit its thread immediately. Synchronize handle access and make a startup timeout able to cancel the worker.

**Delegation.** `delegation.type = client` does not automatically connect the Tanit agent. Handle `session.delegation.created` for client targets, correlate the ID and offset with the conversation, and return a result via `session.commentary.append` with the same delegation ID. The event contains no task text or automatic camera attachment. Route actions through Tanit’s normal authorization flow. For a voice-only feature, handle an unsupported task explicitly. Omitting delegation still selects client mode.

[OpenAI session lifecycle](https://developers.openai.com/api/docs/guides/live-conversations#usage-and-graceful-close) · [Client delegation](https://developers.openai.com/api/docs/guides/live-delegation#configure-client-delegation) · [COM shutdown](https://learn.microsoft.com/en-us/windows/win32/api/combaseapi/nf-combaseapi-couninitialize)

## 5. Protect audio timing and improve throughput

**Lines 394–398, 827–875 and 1104–1176.** A variable-rate stream cannot use the number of submitted frames as its clock. At 15 fps, two successive sends advance 6,000 ticks even if they are ten seconds apart. A ten-second capture interval should advance 900,000 H.264 ticks. At 10 actual fps the current video clock advances only two-thirds of a second per second.

1. Stamp each frame at capture using a monotonic clock shared with audio. Map each output sample’s presentation time to 90 kHz with 64-bit arithmetic and wrap only when assigning the RTP timestamp. Keep the timeline through pauses and encoder restarts. Base Opus timing on captured samples per channel at 48 kHz, including gaps. Use distinct SSRCs and one unique RTCP CNAME per peer for both streams.
2. Keep audio pumping independently of conversion, synchronous encoding, source switching and file I/O. Use a single replaceable video slot and move or swap its payload under a short lock. Drop old video when behind. Do not block the capture callback on encoding. On receive, verify how the installed stack handles ordering, jitter and packet loss. `played` currently counts submitted PCM frames, which does not establish audible playback.
3. Check RTP padding handling against the linked libdatachannel version. The standalone stripper shortened a 17-byte packet to 15 bytes while leaving the padding bit set. Use one padding owner. If stripping manually, operate on raw RTP before depacketization, account for CSRCs and extensions, clear the bit and discard empty or invalid payloads. Test padded and unpadded Opus packets.
4. For text, compare a cropped window at 3–5 fps with 15 fps for motion. These are experimental settings. GPT-Live samples and resizes video. Measure reading accuracy, frame age and CPU. Lower fps reduces work locally. Track billed time separately. For long idle periods test `wake_policy.type = speech` with `idle_timeout_s` set to 15. Video alone will not wake that mode, so leave it off for a silent marker test.
5. The encoder requests synchronous software transforms. Benchmark hardware after isolating audio. A hardware Media Foundation transform needs asynchronous handling. Switching enumeration flags alone is insufficient.

[RTP timing](https://www.rfc-editor.org/rfc/rfc3550.html#section-5.1) · [H.264 clock](https://www.rfc-editor.org/rfc/rfc6184.html#section-5.1) · [Opus timing](https://www.rfc-editor.org/rfc/rfc7587.html#section-4.1) · [WebRTC CNAME and feedback](https://www.rfc-editor.org/rfc/rfc8834.html#section-4.9) · [MFT enumeration](https://learn.microsoft.com/en-us/windows/win32/api/mfapi/nf-mfapi-mftenumex) · [Standby](https://developers.openai.com/api/docs/guides/live-conversations#configure-standby)

### Tested conversion helper

The accompanying `gpt_live_nv12.hpp` precomputes horizontal offsets, computes the source row once per output row and reuses its buffers. It preserves the original nearest-neighbor sampling, color math and top-left chroma selection. This is a CPU optimization. For improved text rendering, separately compare better downscaling or a smaller region of interest.

| BGR24 input → 1280 × 720 | Supplied median | Helper median |
|---|---:|---:|
| 1280 × 720 | 3.64 ms | 1.54 ms |
| 1920 × 1080 | 3.67 ms | 1.56 ms |
| 3840 × 2160 | 3.76 ms | 2.06 ms |

The final header run used GCC 14.2, C++17, `-O3` on a Linux AMD EPYC VM. Each variant reused its output vector. Timings cover conversion only, with two warmups and 60 interleaved calls per case. RGB and BGR output matched byte for byte for eight input sizes with tight and padded rows. The helper rejected all 96 truncated, undersized-stride and negative-stride inputs. These tests passed AddressSanitizer and UndefinedBehaviorSanitizer with leak detection disabled because the environment could not run LeakSanitizer. Recheck with the Windows release build.

Include the header and allocate one `Nv12Scratch scratch;` **outside** the video loop. In the existing `enc_w == w` block, replace lines 1150–1153 with the following code. Retain the current format check. On a failed conversion skip the frame so the previous contents of `pixels` never reach the encoder.

```cpp
const bool valid = scratch.convert(
    copy.data.data(), copy.data.size(), copy.stride,
    copy.width, copy.height, copy.format == pm::video::PixelFormat::RGB24,
    w, h);
if (!valid) {
    logger::warn("gpt-live video frame has an invalid layout");
    continue;
}
const auto& nv12 = scratch.pixels;
```

This assumes an owned contiguous byte buffer with a nonnegative byte stride, where zero means tightly packed. Rate-limit the warning or disable the input after repeated failures. The helper caps output at 1280 × 720. Normalize bottom-up frames in the capture adapter if needed.

## 6. Separate CLI issues

- **Batch mic mode** — Detached stdin and transcription threads reference stack-local queues, mutexes and lambdas. They can survive startup failure or cancellation. Use an interruptible reader and an owned, bounded transcription worker. Join before destruction. Use in-memory audio or unique auto-deleted files. All overlapping requests currently share `pmi_agent_stt.wav`.
- **Batch buffering** — Every idle sample accumulates before speech, about 110 MiB per hour at 16 kHz mono PCM16. Use a short pre-roll and a maximum utterance length. The 2,500 ms clamp also defeats a zero setting if zero means disabled. Send manual commits through the same VAD owner so the next silence cannot commit a duplicate tail.
- **Playback and settings** — Catch playback exceptions inside the thread and signal completion on every exit. The fixed 30-second cutoff also truncates healthy long replies. Resolve the configured STT base URL even when an API key is supplied. In Live mode the passed `json` flag is unused. Keep structured output separate from diagnostics.

## Windows acceptance checks

- [ ] A voice-only session never asks to read a marker. A custom prompt survives connection. The test cannot pass on a session echo or caller transcript.
- [ ] Toggle A → off → B at equal dimensions. Repeat with B missing and with the window closed. Inspect the first decoded picture and verify no new A frame is submitted after local stop acknowledgment.
- [ ] Run 30 minutes at 720p. Track private bytes, outstanding buffer references, capture-to-send age, keyframe requests, maximum audio gap and output underruns. Repeat with a deliberately slow encoder.
- [ ] Exercise an inactive SDP answer, missing mic, missing status file, two simultaneous CLI sessions, Ctrl+C during startup, remote close and a dropped network. Confirm capture ends and final state is truthful.
- [ ] In desktop and mix modes, play an assistant response with a silent mic. Check for a second copy in outbound audio. Verify spoken interruptions and recovery after packet loss.
