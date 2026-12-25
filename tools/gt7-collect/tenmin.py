"""tenmin.py: one line on the collecting races, for the 10-minute updates"""
import re, time, os
os.chdir(r'C:\gt7-collect\tour'); L = [l for l in open('cur.txt').read().split('\n') if l]
t = open('round.log', errors='ignore').read(); rows = t.strip().split('\n')
ok = re.findall(r'^(\S+) (r-\S+) car \d+: (\d+) new cars \((\d+) left\); race: (\d+) compiled.*?(\d+) draws left out', t, re.M)
bad = sorted(set(re.findall(r'(r-\S+): NO RACE', t)) - {o[1] for o in ok})
done = set(open('round.done').read().split('\n')); left = [l for l in L if l not in done]
print(time.strftime('%H:%M'), f'{len(ok)} races done, {len(left)} left; cars {587 - int(ok[-1][3])} of 587; new shaders so far {sum(int(o[4]) for o in ok)}; last three:', '; '.join(f'{o[1]} {o[4]} new' for o in ok[-3:]), '| not started:', ' '.join(bad) or 'none', '| last line:', rows[-1][:110])
