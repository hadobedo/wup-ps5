# Adding a firmware

How 4.51 was brought up, as a procedure you (or an AI agent) can repeat for another firmware. Two things are
per-firmware:

1. **Avcap2's video record** – the struct passed to `sceAvcap2OpenVideo`. Its size and block offsets change between
   firmware generations; a wrong one is refused with `0x81950009` (wrong size/blocks) or `0x81950001` (bad field).
2. **The virtual pad's input request** – the `/dev/hid` ioctl ProsperoSunshine's `pad.c` uses to push the controller
   state. A wrong one leaves a controller the console sees but that never moves.

## Known so far

| Firmware | Record | Source | Pad insert ioctl |
|---|---|---|---|
| 3.20 | unknown (its `OpenVideo` differs from 4.xx) | – | `0x8010482C` (16 bytes) |
| 4.00–4.51 | 0x230 (all four share the same `OpenVideo`) | wup-ps5, `record_4xx` in `payload/src/backend_ps5.c` | `0x8010482C` |
| 5.00–5.50 | unknown | – | `0x8010482C` |
| 6.00–8.60 | unknown | – | `0x8018482C` (24 bytes) |
| 9.20–9.60 | 0x2c0 | ProsperoSunshine (`record_shift` −0x20) | `0x8018482C` |
| 10.01–10.60 | 0x2c8 | ProsperoSunshine (−0x18) | `0x8018482C` |
| 11.x–13.20 | 0x2e0 | ProsperoSunshine | `0x8018482C` |
| 13.42–13.60 | 0x2e8 | ProsperoSunshine (+8) | `0x8018482C` |

Below 6.00 also check the capture resolution enum: up to 5.50 the list is 480, 640, 960, 1280, 1920, 3840 (1080p = 4,
2160p = 5, no 1440p); from 6.02 it has 2560 between them.

## What you need

Decrypted system files of the target firmware (from your own console; nothing from Sony is in this repo):

- `system/common/lib/libSceAvcap2.sprx`
- `system/common/lib/libScePad.sprx`
- `system/vsh/app/NPXS40102/eboot.bin` – Remote Play: it builds a valid record for its own firmware
- `system/vsh/app/NPXS40100/eboot.bin` – SceAvCaptureManager: the service that validates the record

Plus the same files from a firmware that already works (9.60, 10.20 or 4.51) to diff against. Tools: an x86-64
disassembler (llvm-objdump, Ghidra, IDA) and `tools/sprx_syms.py` (exports with names resolved by NID).

## Procedure

**1. Is it a known layout?** Resolve `sceAvcap2OpenVideo` in both libraries and compare the function's bytes:

```sh
python3 tools/sprx_syms.py <new>/libSceAvcap2.sprx sceAvcap2OpenVideo     # address in the text segment
```

If the code is byte-identical to a firmware in the table, the layout is the same (that is how 4.00, 4.03 and 4.50 were
matched to 4.51). Then only the firmware gate needs widening.

**2. Find the record size.** `OpenVideo` hands the record to an IPMI call, method `0xa70001`, with a fixed length
(4.51: `0x3a60`, `movq $0x230, …`; 9.60 `0x3ee0`; 10.20 `0x41a0`). That length is the record size. The library checks
only the encoder-memory block (a mode word and four pointers; mode 0 skips it): everything else is the service's.

**3. Read the layout from Remote Play.** In `NPXS40102/eboot.bin` find the call to `sceAvcap2OpenVideo` (import by
NID) and the constructor that fills its second argument (4.51: constructor `0x1b7e40`, call `0x1b86ca`, record at
`this+0x10`). Write down, in order:

- the u64 block headers (`+0x00` = total size, then each block's size at its start)
- purpose `+0x14` (2), resolution `+0x18`, timing `+0x1c`, 10-bit `+0x20`, codec `+0x24`, resource `+0x28` (180)
- the rate block with the min/max QP pair (4.51: `+0xac`/`+0xb0`)
- the encoder-memory block (leave its mode 0: Remote Play's own fallback when allocation fails)
- **the video-out mode** (4.51: `+0x218`) and the source after it (2 = composited screen)
- anything that names a shared-memory object (4.51: `"/SceRemotePlayImagePaste"` at `+0x170`): **leave it zero**

**4. Check it against the service.** In `NPXS40100/eboot.bin` find the handler for `0xa70001` (4.51: `0xa10`) and every
branch to `0x81950001` / `0x81950009`:

- the field validator (4.51 `0x11570`): ranges for type, purpose, resolution, timing, codec, the mode/source words
- the video-out mode compare (4.51 `0x11bc0`): the record's mode must equal the live `sceAvcap2GetVideoOutMode`
  → `0x81950009` when it doesn't
- the shared-memory open (4.51 `0x11c80` → `0xe410`): a non-empty name is `shm_open`ed; only Remote Play creates it
  → `0x81950001`

**5. Implement.** Copy `record_4xx` in `payload/src/backend_ps5.c`: a ProsperoSunshine record hook that reads the fields
ProsperoSunshine filled in (its own offsets for that firmware's `record_shift`) and writes the new layout. Gate it on
the firmware range (`kernel_get_fw_version()`), allow the small capture sizes if the resolution enum matches, and add
the firmware to the table above and to the README.

**6. Pad input.** In `libScePad.sprx` find `scePadVirtualDeviceInsertData` (4.51 `0x9ad0`, 10.20 `0xa8a0`) and its ioctl
number. `0x8010482C` takes `{u32 handle; u32 pad; u64 state*}`, `0x8018482C` adds a trailing byte. The 0xA8-byte state
block itself has been the same from 3.20 to 12.70. Extend `patches/prospero/pad-insert-old-firmware.patch` if the
boundary (now "below 6.00") is wrong for the new firmware.

**7. Test on the console.** `/data/wup-ps5/log.txt` shows each open:

| Code | Meaning |
|---|---|
| `0x81950001` | invalid argument: from the library (`OpenVideo`'s own checks) or passed through from the service |
| `0x81950008` | the output mode can't hold that resolution, or the resource isn't running |
| `0x81950009` | the service refused the record (size/blocks), or the video-out mode doesn't match |
| `0x81950004` | overrun while reading (too slow a reader; wup-ps5 reads on its own thread) |

Then a stream: `echo status | nc <ps5-ip> 50002` shows the capture size, decode timings and the GamePad's counters.

## Sending it upstream

The record layout and the pad request are ProsperoSunshine's code paths too: a pull request there (its
`docs/firmware-porting.md` and `capture.c`) helps both projects. Keep the evidence (function addresses, the fields
you read) in the PR; don't attach Sony's binaries.
