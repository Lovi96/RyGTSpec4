# GT7 with a sim rig (game updates 1.71 and 1.73)

GT7 in RyGT gives its data to the programs that run belt tensioners, motion, haptic seats, fans, shakers and
force feedback pedals. The switches are on the launcher's **Rig** page (choose GT7 first); all are off at first and
apply at the next game start.

**The first time:** turn the effects down in each program, sit in the seat (or stand clear of it) and keep the
emergency stop in reach. Switch on one program at a time.

## Belt tensioner and motion: Qubic Manager

Qubic Manager knows GT7 on the console, and RyGT answers it as the console does.

1. In Qubic Manager choose the profile **Gran Turismo 7** (or switch on *Switch Qubic Manager to Gran Turismo 7 when
   the game starts*). It stays chosen until you choose another one.
2. Leave the console's address in the profile's *Configure* as it is, or enter `127.0.0.1`.
3. Drive. While that profile is active, the belts work in every race.

## Haptic seat: Sensit Cockpit

1. In Cockpit: *Settings > Games > Gran Turismo 7*: device IP `127.0.0.1`. Without it Cockpit does not
   reach the game and the seat stays still. The launcher's switch (3.) fills it in when it is empty; a console's address stays.
2. On its *Gran Turismo 7* page turn on the effects you want. In the profile it comes with, only wheel slip is on.
3. Press **Force Active** there each time, or switch on *Switch Sensit Cockpit to Gran Turismo 7 when the game starts*:
   the launcher then presses it at the start and lets go at the end (leave the launcher open). This is experimental: it uses Cockpit's own page,
   which an update can change. `logs\setup.log` says what came of it.

Cockpit takes the port that SimHub's own console reader needs. That does no harm: SimHub gets GT7's data another way.

## Wind, shakers and dashboards: SimHub

SimHub 9.11.5 or later. Switch on *Send the car's data to SimHub*. The launcher registers the game as
**Gran Turismo 7 (RyGT)** as soon as the switch is on, and SimHub picks it when GT7 starts. If it does not, choose it in
SimHub's list of games.
SimHub's own *Gran Turismo 7* is for a console on the network and is not needed.

SimHub then drives everything that is set up and switched on in it, not only the fans.

## Simucube ActivePedal: Simucube Tuner

Switch on *Send the car's data to Simucube Tuner* and keep Tuner (3.2 or later) running. The pedal plays the effects
that its profile in Tuner has on: ABS, revs, traction control, wheel lock, G forces. Set them there. Don't let SimHub
drive the same pedal at the same time.

*No engine rumble on the pedal in GT7* keeps the engine's revs from Tuner, in GT7 only; every other effect stays. Shift
lights that Tuner drives get no revs then either. To have no rumble in any game, switch the RPM effect off in the pedal's
profile in Tuner instead.

## If something does not move

- The game must have been started after the switch was set, and you must be driving: menus, pauses and replays are
  sent as "at rest".
- The game takes its two data ports (UDP 33739 and 33741) once, when it starts. A program that holds them (another
  copy of the game, a console tool) must be closed first.
- Windows Firewall must let *Gran Turismo 7.exe* and the rig program receive on private networks.
