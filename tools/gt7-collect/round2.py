"""round.py <build> <list file>: races one after the other, "region to layout time seconds" a line; every race gives rivals new cars (cars.txt); the user's own game goes first"""
import subprocess, sys, os, time, random, re
os.chdir(r'D:\RyGT-dev\tour'); build, lst = sys.argv[1:3]
BASH = r'C:\Program Files\Git\bin\bash.exe'
def user_plays():
    o = subprocess.run(['pwsh', '-NoProfile', '-c', r"(Get-Process 'Gran Turismo 7','RyGTLauncher' -EA SilentlyContinue | Where-Object Path -like 'E:\Gran Turismo 7\RyGT\game\*').Count"], capture_output=True, text=True).stdout.strip()
    return o not in ('', '0')
def say(t):
    t = time.strftime('%T ') + t; print(t, flush=True); open('round.txt', 'a').write(t + '\n')
FAST = re.compile(r'gr3|gr2|gr1|gt3|lmp|vgt|gt500|_gr4', re.I)
def player():
    try: cars = [l.split() for l in open('cars.txt.all')]
    except OSError: return 3565
    if not cars: return 3565
    used = set(open('players.txt').read().split()) if os.path.exists('players.txt') else set()
    fast = [c for c, n in cars if FAST.search(n) and 'vgt' not in n and c not in used] or [c for c, n in cars if c not in used]
    return random.choice(fast)
failed = {}
while True: # the list is read anew each time: it can be changed while this runs
    done = open('round.done').read().split('\n') if os.path.exists('round.done') else []
    line = next((l for l in open(lst).read().split('\n') if l.strip() and l[0] != '#' and l not in done and failed.get(l, 0) < 1), None)
    if line is None: break
    if os.path.exists('round.build'): build = open('round.build').read().strip() # another build from the next race on
    r, to, lay, t, sec = line.split()
    for attempt in range(2):
        while user_plays(): say('the user plays: waiting'); time.sleep(60)
        before = open('cars.txt').read() if os.path.exists('cars.txt') else ''
        car = player(); id_ = f'r-{r}-{to}-{lay}-{t}'
        env = dict(os.environ, WORDS='carsweep', WAIT=sec)
        with open('round.out', 'w') as out:
            p = subprocess.Popen([BASH, 'race.sh', id_, r, to, lay, t, build, f'SHADGT_PLAYER_CAR={car}', 'SHADGT_PREPARE_SHADERS=0', 'SHADGT_COMPILE_PLAY_WIDTH=6', 'SHADGT_RIVAL_CARS=D:/RyGT-dev/tour/cars.txt'], env=env, stdout=out, stderr=subprocess.STDOUT)
            stopped = False
            while p.poll() is None:
                try: p.wait(8)
                except subprocess.TimeoutExpired: pass
                if p.poll() is None and not stopped and user_plays():
                    say('the user starts the game: mine ends'); subprocess.run([sys.executable, 'drive.py', 'stop']); stopped = True
        o = open('round.out', errors='ignore').read()
        s = subprocess.run([sys.executable, 'shsum.py', f'sweep/{id_}.err'], capture_output=True, text=True).stdout.strip()
        new = len(open('cars.txt').read().split()) - len(before.split()) if os.path.exists('cars.txt') else 0
        if 'NO RACE' in o or stopped or 'in 0 s' in s:
            open('cars.txt', 'w').write(before); say(f'{id_}: NO RACE {o[:160]!r}'); continue
        open('players.txt', 'a').write(f'{car}\n'); open('round.done', 'a').write(line + '\n')
        say(f'{id_} car {car}: {new} new cars ({587 - len(before.split()) - new} left); {s}'); break
    else: failed[line] = 1
say('round over')
