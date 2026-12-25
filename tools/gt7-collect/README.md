# Collecting GT7's shaders with self-driven races

Scripts for a test copy of the game (never the player's own): `round2.py <build> <list>` drives one full lap on
each line of the list ("region track layout time seconds", see `layouts-to-drive.txt`) with `race.sh`, at three
times the speed (word `carsweep`), rivals from cars not shown yet (`SHADGT_RIVAL_CARS`, DIAG-GT7-808/809).
`tenmin.py` prints the progress. They expect to lie in `C:\gt7-collect\tour`, builds in `C:\gt7-collect`. The wheel gets no force
(`RYGT_WHEEL_DRY=1`), and no game starts unless `portguard.py` holds the rig's telemetry ports.
