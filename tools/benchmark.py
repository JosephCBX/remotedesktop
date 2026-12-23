"""Run real hardware loopback cases; never substitute simulated measurements."""
import argparse
import csv
import json
import pathlib
import statistics
import subprocess
import time

p = argparse.ArgumentParser()
p.add_argument('--exe', default='build/lantern.exe')
p.add_argument('--output', default='build/benchmarks')
p.add_argument('--seconds', type=int, default=10)
p.add_argument('--codec', choices=['h264', 'h265', 'av1'], default='h264')
p.add_argument('--preset', choices=['p1', 'p4'], default='p1')
p.add_argument('--live-capture', action='store_true')
args = p.parse_args()
out = pathlib.Path(args.output)
out.mkdir(parents=True, exist_ok=True)
results = []
for width, height in [(1920, 1080), (2560, 1440)]:
    for fps in [60, 120, 240]:
        prefix = out / f'{width}x{height}-{fps}-{args.codec}-{args.preset}-{time.time_ns()}'
        cmd = [str(pathlib.Path(args.exe).resolve()), '--benchmark', '--seconds', str(args.seconds),
               '--resolution', f'{width}x{height}', '--fps', str(fps), '--codec', args.codec,
               '--preset', args.preset, '--output', str(prefix)]
        if args.live_capture:
            cmd.append('--live-capture')
        run = subprocess.run(cmd, capture_output=True, text=True, timeout=args.seconds + 40)
        prefix.with_suffix('.log').write_text(run.stdout + '\n' + run.stderr, encoding='utf-8')
        row = dict(resolution=f'{width}x{height}', requested_fps=fps, codec=args.codec,
                   preset=args.preset, exit_code=run.returncode, source='desktop' if args.live_capture else 'generated-gpu',
                   environment='same-machine encrypted loopback; headless sink', duration_seconds=args.seconds)
        for side in ['host', 'client']:
            file = pathlib.Path(str(prefix) + f'-{side}.csv')
            if not file.exists():
                continue
            with file.open(newline='') as stream:
                samples = list(csv.DictReader(stream))
            # Skip startup; CSV timing quantiles still describe all instrumented
            # samples since session start, and are labelled accordingly.
            tail = samples[3:]
            row[side + '_samples'] = len(tail)
            for metric in ['capture_output_fps', 'encoded_fps', 'decoded_fps', 'encode_p50_ms',
                           'encode_p95_ms', 'encode_p99_ms', 'decode_p50_ms', 'decode_p95_ms',
                           'decode_p99_ms', 'input_dispatch_p95_ms', 'submit_interval_p95_ms']:
                values = [float(r[metric]) for r in tail if r.get(metric)]
                if values:
                    row[side + '_' + metric] = statistics.median(values) if metric.endswith('fps') else values[-1]
        results.append(row)
        (out / 'results.json').write_text(json.dumps(results, indent=2), encoding='utf-8')
        print(json.dumps(row), flush=True)
