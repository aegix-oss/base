"""Compare OFF callbacks, ON callbacks and ON coroutine Timer::async_wait.

Example:
  python run_timer_cpu.py --on path/to/on/base_timer_benchmark \
      --off path/to/off/base_timer_benchmark --output timer-cpu.jsonl
Use --adb SERIAL and optional --strip TOOL for an Android Debug Bridge device.
Each workload runs three times with rotated execution order. Results are JSONL.
"""

import argparse
import json
from pathlib import Path
import shlex
import subprocess
import tempfile

p = argparse.ArgumentParser()
p.add_argument('--on', required=True)
p.add_argument('--off', required=True)
p.add_argument('--output', required=True)
p.add_argument('--adb')
p.add_argument('--strip')
p.add_argument('--cases', nargs='+', choices=['idle', 'sparse', 'normal', 'dense'])
a = p.parse_args()
commands = {'callback_off': (a.off, 'callback'),
            'callback_on': (a.on, 'callback'),
            'coroutine_on': (a.on, 'coroutine')}
if a.adb:
    adb = ['adb', '-s', a.adb]
    destination = '/tmp/base-timer-cpu-20261211'
    subprocess.run(adb + ['shell', 'mkdir -p ' + destination],
                   stdin=subprocess.DEVNULL, check=True)
    with tempfile.TemporaryDirectory() as tmp:
        for name, source in [('off', a.off), ('on', a.on)]:
            upload = source
            if a.strip:
                upload = str(Path(tmp) / ('timer-' + name))
                subprocess.run([a.strip, '--strip-debug', '-o', upload, source], check=True)
            subprocess.run(adb + ['push', upload, destination + '/timer-' + name],
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, check=True)
    subprocess.run(adb + ['shell', 'chmod +x ' + destination + '/timer-*'],
                   stdin=subprocess.DEVNULL, check=True)
    commands = {'callback_off': (destination + '/timer-off', 'callback'),
                'callback_on': (destination + '/timer-on', 'callback'),
                'coroutine_on': (destination + '/timer-on', 'coroutine')}

cases = [('idle', 256, 0, 3000), ('sparse', 1, 10000, 10000),
         ('normal', 64, 10000, 5000), ('dense', 256, 1000, 5000)]
if a.cases:
    cases = [case for case in cases if case[0] in a.cases]
labels = list(commands)
out = Path(a.output)
out.parent.mkdir(parents=True, exist_ok=True)
with out.open('w', encoding='utf-8') as output:
    for repeat in range(3):
        for case, count, period, duration in cases:
            # Rotate paired execution order to reduce ordering/thermal bias.
            order = labels[repeat:] + labels[:repeat]
            for label in order:
                executable, mode = commands[label]
                args = [executable, mode, str(count), str(period), str(duration)]
                if a.adb:
                    command = shlex.join(args) + '; result=$?; echo BENCH_EXIT:$result'
                    raw = subprocess.check_output(adb + ['shell', command],
                        stdin=subprocess.DEVNULL, stderr=subprocess.STDOUT, timeout=180)
                    text = raw.decode(errors='replace')
                    if int(text.rsplit('BENCH_EXIT:', 1)[1].strip()) != 0:
                        raise RuntimeError(text)
                else:
                    text = subprocess.check_output(args, stdin=subprocess.DEVNULL,
                        stderr=subprocess.STDOUT, timeout=180).decode(errors='replace')
                record = json.loads(next(line for line in text.splitlines()
                                         if line.startswith('{')))
                if record['fires'] != record['expected_fires']:
                    raise RuntimeError('incomplete workload: ' + text)
                record.update(case=case, label=label, repeat=repeat + 1)
                output.write(json.dumps(record) + '\n')
                output.flush()
                print(f"{case} {label} repeat={repeat+1} "
                      f"cpu={record['cpu_percent']:.3f}% "
                      f"cpu_ms={record['cpu_ms']:.3f} "
                      f"wall_ms={record['wall_ms']:.1f} fires={record['fires']}", flush=True)
print(f'COMPLETE: {len(cases) * 9} validated samples', flush=True)
