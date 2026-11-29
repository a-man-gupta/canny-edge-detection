"""ECE024 Canny benchmark. Run from the repository root via make report."""
import argparse
import math
import os
from pathlib import Path
import re
import statistics
import subprocess
import tempfile


def run(command, env=None, cwd=None):
    return subprocess.check_output([str(x) for x in command], env=env, cwd=cwd,
                                   universal_newlines=True)


def physical_cpus():
    cores = {}
    for cpu in sorted(os.sched_getaffinity(0)):
        topology = Path('/sys/devices/system/cpu/cpu{}'.format(cpu)) / 'topology'
        key = tuple(int((topology / field).read_text()) for field in
                    ('physical_package_id', 'core_id'))
        cores.setdefault(key, cpu)
    return [cores[key] for key in sorted(cores)]


def frame(binary, image, width, height, cpus, trials, profile=False):
    env = dict(os.environ, OMP_PROC_BIND='close', OMP_PLACES='cores', CANNY_MASK_SEEDS='1')
    env.pop('CANNY_STAGE_TIMES', None)
    if profile:
        env['CANNY_STAGE_TIMES'] = '1'
    log = run(['taskset', '-c', ','.join(map(str, cpus)), binary, width, height,
               len(cpus), 320, trials, image, 'row'], env)
    if not log.rstrip().endswith(' exact'):
        raise RuntimeError(log)
    samples = [list(map(float, line.split()[1:])) for line in log.splitlines()
               if line.startswith('trial ')]
    if len(samples) != trials:
        raise RuntimeError(log)
    return sorted(samples)[len(samples)//2], log


def kernel_table(cpu):
    print('\nStandalone L1, one core | integer operations per core cycle')
    print('{:<21} {:>9} {:>9} {:>10} {:>9}'.format('Kernel', 'Measured', 'Peak', '% of peak', 'Hot FLOPs'))
    cases = [('Gaussian', 47.12, ['build/gaussian_l1.x', 'band']),
             ('Sobel', 48.00, ['build/sobel.x', 10000, 7]),
             ('NMS + threshold', 41.38, ['build/nms.x', 10000, 7]),
             ('Hysteresis sparse', 17.00, ['build/hysteresis_l1.x', 'packed', 'sparse']),
             ('Hysteresis dense', 77.75, ['build/hysteresis_l1.x', 'packed', 'dense'])]
    env = dict(os.environ, SIZE='256')
    for key in ('TRACE_ONLY', 'CHECK_ONLY', 'CANNY_RAW_EVENT'):
        env.pop(key, None)
    for name, peak, cmd in cases:
        log = run(['taskset', '-c', cpu] + cmd, env)
        if name.startswith('Hysteresis'):
            measured = statistics.median(float(x.split(',')[-1]) for x in log.splitlines())
        else:
            measured = float(re.search(r'int_ops_per_cycle ([\d.]+)', log).group(1))
        print('{:<21} {:9.2f} {:9.2f} {:9.1f}% {:9d}'.format(name, measured, peak, 100*measured/peak, 0))


def report(args, base=None):
    regressions = []
    cpus = physical_cpus()
    counts = [int(n) for n in args.cores.split(',')]
    if args.trials < 1 or any(n < 1 or n > len(cpus) for n in counts):
        raise ValueError('Choose positive trials and 1..{} physical cores'.format(len(cpus)))
    if base is None:
        kernel_table(cpus[0])
    print('\nNative photos | median wall-clock milliseconds per frame | scalar-verified labels and edges')
    print('Image   Cores   Filters   Tracking    Total   vs scalar' +
          ('   Base ms   Speedup' if base else '    MPix/s'))
    for label, width, height, filename in [('1080p',1920,1080,'photo-1920.raw'),
                                          ('4K',3840,2160,'canny-apollo-native4k.raw')]:
        image = args.inputs / filename
        for n in counts:
            current = 'build/canny_fast.x'
            if base:
                # Reverse the launch order in round two to reduce order bias.
                samples = {current: [], base: []}
                for binary in (base, current, current, base):
                    sample, log = frame(binary, image, width, height, cpus[:n], args.trials)
                    samples[binary].append(sample)
                    if binary == current:
                        scalar = float(re.search(r'scalar_ms=([\d.]+)',log).group(1))
                total, filters, tracking = map(statistics.mean, zip(*samples[current]))
                old = statistics.mean(x[0] for x in samples[base])
                extra = '{:9.3f} {:8.2f}x'.format(old, old/total)
                if total > old * (1 + args.max_regression_pct / 100):
                    extra += '  REGRESSION'
                    regressions.append('{} at {} core(s): {:.1f}% slower'.format(
                        label, n, 100*(total-old)/old))
            else:
                (total, filters, tracking), log = frame(current,image,width,height,cpus[:n],args.trials)
                scalar = float(re.search(r'scalar_ms=([\d.]+)',log).group(1))
                extra = '{:10.1f}'.format(width*height/total/1000)
            print('{:6} {:6} {:9.3f} {:10.3f} {:8.3f} {:10.2f}x {}'.format(
                label,n,filters,tracking,total,scalar/total,extra),flush=True)
            if args.stages:
                _, log = frame(current,image,width,height,cpus[:n],args.trials,True)
                rows = re.findall(r'worker_ms gaussian=([\d.]+) sobel=([\d.]+) nms=([\d.]+)',log)[1:]
                g,s,m = map(statistics.median, zip(*[tuple(map(float,r)) for r in rows]))
                print('       Separate profiled run, summed worker-ms: Gaussian {:.3f}, Sobel {:.3f}, NMS {:.3f}'.format(g,s,m))


    if regressions:
        raise SystemExit('Exceeded {:.1f}% latency tolerance: {}'.format(
            args.max_regression_pct, ', '.join(regressions)))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--inputs', type=Path, default=Path('canny-fusion-inputs'))
    parser.add_argument('--cores', default='1,8,16')
    parser.add_argument('--trials', type=int, default=7)
    parser.add_argument('--base', help='Build a Git revision and compare with this working tree')
    parser.add_argument('--stages', action='store_true', help='Also profile individual filter stages')
    parser.add_argument('--max-regression-pct', type=float, default=5.0,
                        help='Fail an A/B run if any case exceeds this latency increase (default 5%%)')
    args = parser.parse_args()
    if not math.isfinite(args.max_regression_pct) or args.max_regression_pct < 0:
        parser.error('Regression tolerance must be finite and nonnegative')
    if args.base:
        revision = run(['git','rev-parse','--verify', args.base+'^{commit}']).strip()
        with tempfile.TemporaryDirectory(prefix='canny-base-') as tmp:
            archive = Path(tmp)/'source.tar'
            subprocess.check_call(['git','archive','--output',str(archive),revision])
            subprocess.check_call(['tar','-xf',str(archive),'-C',tmp])
            subprocess.check_call(['make','-s','-j4','build/canny_fast.x'],cwd=tmp)
            print('Baseline {} | speedup = baseline / working tree | two order-reversed rounds'.format(revision[:8]))
            report(args, str(Path(tmp)/'build/canny_fast.x'))
    else:
        report(args)
