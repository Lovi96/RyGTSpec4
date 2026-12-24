# GT7's data for sim rigs (FEAT-GT7-793)

Two ways, chosen by what each program can take.

## The game's own output

GT7 1.71 (and 1.73, same packet) has the console's Simulator Interface complete, and RyGT's network layer gives it real sockets. Nothing was
added for it. Tested on 2026-12-23 with stand-ins for both programs at once, 90 packets a second in a race.

| Asks at | Answers to | Packet | Used by |
|---|---|---|---|
| UDP 33739 | the asker's 33740 | by letter: A 0x128, B 0x13c, ~ 0x158, C 0x170 | Sensit Cockpit |
| UDP 33741 | the asker's 33742 | the same | Qubic Manager (C) |

One letter every few seconds asks; 15 s without one ends it. Salsa20, key: the first 32 letters of "Simulator Interface
Packet GT7 ver 0.0". The game binds both ports once, about 16 s after its start; when another program has them then,
there is no data in that session. Four askers at most. Two programs on one PC can't share one pair: both answers go
to the same port.

The packet is made for every step of the game (90 a second in a VR race) in a plain buffer, whole (0x170), at the
service's +0x1dc. Fields: `Decode` in `renderer/ryty_gpu/ryty_rig_core.h`.

## What RyGT sends

`ryty_rig.cpp` copies that buffer after each update (`TelemetryUpdateHookGt7`) and wakes one thread for each program:

- **SimHub** (`RYGT_RIG_SIMHUB`): its "external sim" datagram to UDP 33760 on this PC. The definition file is
  `loader/launcher-gt7/rygt-gt7.simdef`; its field list, the `Fields` table and `Datagram` must stay the same, in the
  same order, or SimHub refuses the datagram: raise the layout's version and the signature in the tests with it.
  SimHub looks which game runs only when a process starts or ends, and reads a new registration a few seconds after it
  was written: the launcher registers when it opens and when the switch is set, not only at the game's start (FIX-GT7-851).
- **Simucube Tuner** (`RYGT_RIG_PEDAL`): its open sc-api: shared memory names the ports and values, TCP registers, UDP
  carries the values. Only telemetry is asked for: RyGT never moves the pedal itself, its profile's effects do.
  `RYGT_RIG_PEDAL_NO_REVS` sends the engine as standing still (FEAT-GT7-850): no engine rumble.

At rest (paused, loading, menus, replays, no packet for 250 ms, the end of the game) both get zeros.

The packet has no ABS flag. The car's class has a state for it (slot 0x278) beside the traction control's (0x270), which
the game reads for the packet's flag 0x800 at 0x1d11883: there it asks for both (`AskCar`). That state is 1 while ABS is
on and 2 from the first touch of the brake, without any slip, so it only says whether ABS can work. "At work" is a wheel
8 % slower than the road under braking: from there on the test car braked no harder (16 m/s², 23 December 2026).

## Tests

**A rig moves on real data: no unattended race may reach it.** `RYGT_RIG_PORTS=10000` moves the game's four ports by
that much and lets the two switches above take only test targets; the game ends itself if the ports can't be moved.
Test scripts set it for every run.

- `renderer/ryty_gpu/ryty_rig_tests.cpp`: the values, both formats, broken input; no game needed.
- `renderer/tools/rig/rig_listen.py`: stands in for all four programs on the test ports.
- `renderer/tools/rig/simhub_check.ps1`: SimHub's own reader, in a process of its own, on the definition and a datagram.
- `RYGT_RIG_TRACE=<file>`: every packet with its time (8 bytes), four bytes of the driving aids and the packet.
