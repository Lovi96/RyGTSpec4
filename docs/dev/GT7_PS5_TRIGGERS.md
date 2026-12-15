# GT7's PS5 trigger effects (FEAT-GT7-256)

GT7 works out its adaptive trigger effects itself, on PS4 as on PS5. Only the PS4 version's pad
layer drops them. `core/libs/prx/libScePad/src/Gt7Triggers.cpp` picks them up and sends them to the
DualSense the way the PS5 version does. The feature is off by default. The Controls page's
"PS5 trigger effects" switch turns it on (`Input.gt7_ps5_triggers` in
`user\input_config\controller.json`), and so does `RYGT_GT7_PS5_TRIGGERS=1`.

## How the game sends them

Addresses are ELF addresses. The converted executable has them at + 0x10000.

| | PS5 1.71 (PPSA01317) | PS4 1.71 (CUSA24769) |
| --- | --- | --- |
| Builds the pad output message (version 0x11) | 0x1b620 | 0x3371f90 |
| Pad object's message handler (vtable slot +0x18) | 0x1b6a0, keeps the trigger bytes | 0x3350030, the same without the trigger copy |
| Output thread sending scePadSetTriggerEffect | 0x3703a0 (call at 0x3706a2) | none |

The message is `+0x00` u16 version, `+0x02`/`+0x04` rumble, `+0x06..+0x0c` light bar and flags.
From version 0xf it also holds ten u16 at `+0x0e`, and the low byte of each is the request:
for L2 then R2, mode, position, end position, strength (amplitude for vibration) and frequency.
PS5's output thread sends both triggers each tick (mask 3) with these clamps:

| Mode | Parameters sent |
| --- | --- |
| 1 feedback | position ≤ 9, strength ≤ 8 |
| 2 weapon | start ≤ 7, end ≤ 8, strength ≤ 8 |
| 3 vibration | position ≤ 9, amplitude ≤ 8, frequency as given |
| other | off |

`Gt7TriggerRequest.hpp` does the same, and `core/libs/tests/Gt7TriggerRequest.cpp` tests it.
The result goes through `Pad::SetTriggerCommand`, the path scePadSetTriggerEffect takes. The input
bridge therefore plays it as the game's own command: it takes priority over the renderer's
telemetry triggers and follows the Overall trigger strength. Until the game sends an active effect,
the telemetry triggers stay. Turning the switch off while playing hands the triggers back to them
(`Pad::ClearTriggerCommands`).

## Tuning tables

The effects come from the game's own tables, which both versions contain:
`GTSim::_AdaptiveTriggerBrake` (brake_gap, brake_kickback), `GTSim::AdaptiveTriggerAccel`
(PadATrigAccelKB*), and `GTSim::_ABCRumbleParam` (brake_abs_*, brake_lock_*, wheel_spin_*:
amplitude, frequency, threshold, saturate).

## Log

The `[gt7-triggers]` lines on stderr show the following:

- the install line, or no line for another game or version;
- the first 40 distinct requests (`new request`);
- every 3000 messages, a count of messages, how many had trigger fields, and how many had an effect.

If a race shows messages with trigger fields but never an effect, the PS4 game is not filling the
request. `RYGT_GT7_PS5_TRIGGERS_LOG=1` logs every change of request.
