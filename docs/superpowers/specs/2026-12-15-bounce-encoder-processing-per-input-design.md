# Bounce Encoder 1.6.0 — processing per input (design)

Approved by the owner on 15.12.2026. Base: main e1e22db (1.5.0).

## Goal

Today a station's Stereo Tool processes either the whole AES67 mix (all AES inputs) or the Icecast input, per source (1.4). The owner wants any combination of single inputs: AES 1, AES 2, AES 3 and the Icecast input, e.g. only AES 1 and Icecast. Stations differ. In some, the inputs play at the same time (music + microphone). In others, they replace each other (studio A / studio B / backup). Both cases must work.

## Decision: two buses per station, one Stereo Tool

Rejected:
- Switching processing by "which input plays". It fails when inputs play at the same time.
- One Stereo Tool per input. It costs up to 4× CPU and licences.

Chosen design:
- **Wet bus:** the station sums the selected ("processed") inputs that play. This bus goes into Stereo Tool.
- **Dry bus:** the station sums the other inputs. This bus bypasses Stereo Tool.
- **Delay:** the dry bus is delayed by exactly the delay the wet bus gets (the worker's latency), so the two never drift apart.
- **Output:** the station output is wet-after-Stereo-Tool + dry. It feeds the Icecast streams and the AES67 output, as today.
- **Resources:** one Stereo Tool instance per station, as today. CPU and licence count do not change.

## Behaviour

1. **Selection.**
   - Per AES input: `InputConfig::processing` (bool).
   - For the Icecast input: `ProcessingSources::icecast`, unchanged.
   - Any combination is allowed. "Processing on" (`ProcessingConfig::enabled`) still means "configured" (preset, key).
2. **Routing.** The worker is routed (fed) while at least one selected input belongs to the playing source:
   - playing AES67: at least one enabled, selected AES input;
   - playing Icecast: `sources.icecast`.

   Otherwise the worker stays up, unfed and faded out, and the station feeds the streams itself, exactly as the 1.4 "source not processed" path ("źródło bez processingu").
3. **Signal while routed.**
   - The station hands the worker two stereo blocks per 10 ms: wet and dry, at the same mix position.
   - The 1.4 source crossfade (AES67 mix ↔ Icecast, 5 ms) is applied to both buses, the same way: each source's contribution goes to the bus that its selection names.
   - The worker outputs `ST(wet)` + `dry`. The dry block is delayed so it lines up with the processed wet block, frame for frame.
   - While the worker is in bypass (starting, failed, too slow, licence, saving, a preset change crossfade), it outputs `wet + dry`, both unprocessed and on the same delay. It never outputs silence.
   - A worker crossfade between processed and unprocessed (start, preset change, restart) touches only the wet part. The dry part plays on, unchanged.
4. **Live change of the selection.**
   - An input moved between buses crossfades over kRampFrames (5 ms): it fades out of one bus and fades into the other at the same frames. There is no step, and nothing is repeated or skipped.
   - When the change switches the route (e.g. the last selected input of the playing source is deselected), the 1.4 route switch applies (fade out / resume) as today.
   - No Stereo Tool restart and no stream restart.
5. **Unchanged.**
   - Failover (1.4), meters, the AES67 output, the processing worker's protections (bypass, crash guard, licence, CPU warning) and the AES67 delay rules (`base + delay_frames()`).
   - A station without processing runs exactly as before, bit for bit.
   - A station with all its inputs selected (and/or Icecast) gives the same output as 1.5. The dry bus is silent and adds nothing; bit for bit with the fake library.
6. **Old configs and rollback.**
   - A file without a per-input `processing` key gets `processing = sources.aes67` on every input. A 1.5 file with "wejścia AES67" on processes all AES inputs, as before.
   - `sources.aes67` is still written, as "any input selected". A 1.5 encoder that reads a 1.6 file then processes all AES inputs (documented).
   - Export and import carry the new key.
7. **Panel.**
   - In the station dialog, the „Processing” row „Przetwarzaj:” has one toggle per configured input, „AES 1 · <input name>”, „AES 2 · …”, „AES 3 · …”, plus „wejście Icecast” (shown when the station has an Icecast input).
   - A disabled input's toggle is shown dimmed. It is still saved.
   - A new input is selected when every other AES input of the station is selected (so "all" stays "all"). Otherwise it is not selected.
   - Switching processing on with nothing selected selects all AES inputs, as today.
   - Hint, shown when some AES inputs are selected and some are not: „Wejścia bez processingu omijają Stereo Tool i grają z tym samym opóźnieniem; zwykle będą cichsze od przetworzonych — ustaw ich gain.”
   - Statistics and status: the processing line names what is processed, e.g. „przetwarza: AES 1, Icecast”.
8. **Version** 1.6.0, with the docs (ENCODER-INSTALL ch. 11, ENCODER-TESTING new tests, README, CZYTAJ in the release).

## Interfaces (fixed before the parallel tasks)

- `encoder/include/bam/encoder/config.hpp`: `InputConfig::processing` (bool, default false), JSON key `"processing"` in each input object.
- `ProcessingSources::aes67` stays in the struct. After `normalize_config` it equals "any enabled-or-disabled input has processing". Only the config code derives it. The engine must not use it for routing.
- Station → worker: `ProcessingWorker::push(const float* wet, const float* dry, size_t frames, uint64_t pos)`. `dry` may be null, meaning silent. That is the all-selected case, bit for bit as before.
- Status: `ProcessingStatus` (or the HTTP processing object) gets `processed_inputs`: the selected input names in order, with „Icecast” last when selected. The panel uses it for the line in Statistics.

## Testing (127.0.0.1 only, fake library)

- **Two inputs playing at once**, AES 1 selected (fake preset gain 2.0) and AES 2 not: the output equals 2·A1 + A2, frame-aligned, bit for bit, also on the AES67 output.
- **All inputs selected:** the same output as 1.5, bit for bit (regression).
- **Live move of an input between buses:** no click (`max_step`), nothing repeated or skipped. The worker is kept, and no stream restarts.
- **Bypass** (fake failure / too slow) with a mixed selection: the output is A1 + A2 on the same delay, with no silence and no step beyond the existing ramp bounds.
- **Routing:** deselecting the last selected input of the playing source gives the 1.4 „źródło bez processingu” path. Selecting it again resumes.
- **Icecast + AES 1 selected with a failover:** each source's part is on its bus.
- **Config:** migration from a 1.5 file (sources.aes67 true/false), round trip, derived `sources.aes67`, import/export, HTTP save/validation.
- **Panel:** node tests for the toggles, the default for a new input and the hint.
- The full suite runs on a quiet machine. The timing tests of this group are known to fail on loaded GitHub macOS runners (see the 1.5.0 release).
