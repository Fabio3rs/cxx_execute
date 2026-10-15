#!/usr/bin/env python3
"""Real, sequential measurements. No third-party Python packages required."""
import argparse
import json
import hashlib
import math
import os
from pathlib import Path
import platform
import re
import shutil
import statistics
import subprocess
import tempfile
import time

SOURCE = '''#include <cstdlib>
#include <unistd.h>
#include <vector>
#include <string>
#include "value.hpp"
int main() {
    const char* fd = std::getenv("CXX_EXECUTE_BENCH_FD");
    if (fd) { const auto n = write(std::atoi(fd), "!", 1); (void)n; }
    std::vector<std::string> values = {"one", "two", "three"};
    return values.size() != 3 || VALUE < 0;
}
'''


def summary(values):
    ordered = sorted(values)
    return {'median': statistics.median(values),
            'p95': ordered[max(0, math.ceil(len(values) * 0.95) - 1)],
            'samples': values}


def size(path):
    return sum(p.stat().st_size for p in path.rglob('*') if p.is_file() and not p.is_symlink()) if path.exists() else 0


def measure(command, environment, cwd):
    read_fd, write_fd = os.pipe()
    environment = dict(environment, CXX_EXECUTE_BENCH_FD=str(write_fd))
    start = time.perf_counter_ns()
    proc = subprocess.Popen(command, env=environment, cwd=cwd, pass_fds=(write_fd,),
                            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    os.close(write_fd)
    try:
        # Drain compiler diagnostics concurrently to avoid filling stderr before main.
        import threading
        chunks = []
        reader = threading.Thread(target=lambda: chunks.append(proc.stderr.read()))
        reader.start()
        ready = os.read(read_fd, 1)
        entered_main = time.perf_counter_ns()
        proc.wait(timeout=180)
        reader.join()
        diagnostic = b''.join(chunks).decode(errors='replace')
        if proc.returncode != 0 or ready != b'!':
            raise RuntimeError(f'benchmark failed: {command}\n{diagnostic}')
        stages = {name: float(value) for name, value in re.findall(r'^([^\n]+): ([0-9.]+) ms$', diagnostic, re.M)}
        return (entered_main - start) / 1e6, stages
    finally:
        os.close(read_fd)
        proc.stderr.close()
        if proc.poll() is None:
            proc.kill(); proc.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--samples', type=int, default=20)
    parser.add_argument('--warmups', type=int, default=3)
    parser.add_argument('--compilers', default='g++,clang++')
    parser.add_argument('--profiles', default='base,O2,pipe,lld')
    parser.add_argument('--scenarios', default='cold,no_pch,prepared_pch,hit,source_change,header_change')
    parser.add_argument('--output', type=Path, default=Path('benchmarks/results.json'))
    args = parser.parse_args()
    if args.samples < 1 or args.warmups < 0:
        parser.error('samples must be positive and warmups non-negative')
    executable = str(args.executable.resolve())
    profiles = {'base': [], 'O2': ['--cxxflag=-O2'], 'pipe': ['--cxxflag=-pipe'], 'lld': ['--ldflag=-fuse-ld=lld']}
    results = {'machine': platform.platform(), 'cpu': platform.processor(),
               'launcher': subprocess.check_output([executable, '--version'], text=True).strip(),
               'timestamp_utc': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
               'samples': args.samples, 'warmups': args.warmups, 'results': [], 'skips': [],
               'measurement': 'Parent monotonic elapsed time from before Popen to receipt of the first-main pipe marker, including OS scheduling.'}
    results['launcher_sha256'] = hashlib.sha256(Path(executable).read_bytes()).hexdigest()
    results['cpu_model'] = next((line.split(':', 1)[1].strip() for line in Path('/proc/cpuinfo').read_text().splitlines() if line.startswith('model name')), platform.machine())
    startups = []
    for i in range(args.warmups + args.samples):
        start = time.perf_counter_ns()
        subprocess.run([executable, '--version'], stdout=subprocess.DEVNULL, check=True)
        if i >= args.warmups:
            startups.append((time.perf_counter_ns() - start) / 1e6)
    results['version_startup_ms'] = summary(startups)
    with tempfile.TemporaryDirectory(prefix='cxx_execute-benchmark-') as name:
        root = Path(name); scripts = root / 'scripts'; scripts.mkdir()
        script = scripts / 'bench.cpp'; script.write_text(SOURCE)
        header = scripts / 'value.hpp'; header.write_text('#define VALUE 1\n')
        environment = dict(os.environ)
        for variable in ('CXX', 'CPPFLAGS', 'CXXFLAGS', 'LDFLAGS', 'LDLIBS', 'CPATH', 'CPLUS_INCLUDE_PATH', 'LIBRARY_PATH', 'COMPILER_PATH'):
            environment.pop(variable, None)
        environment['XDG_CONFIG_HOME'] = str(root / 'config')
        for compiler_name in args.compilers.split(','):
            compiler = shutil.which(compiler_name)
            if not compiler:
                results['skips'].append(f'compiler unavailable: {compiler_name}')
                continue
            version = subprocess.check_output([compiler, '--version'], text=True).splitlines()[0]
            for profile in args.profiles.split(','):
                if profile == 'lld' and not shutil.which('ld.lld'):
                    results['skips'].append('lld unavailable'); continue
                cache = root / ('cache-' + compiler_name.replace('/', '_') + '-' + profile)
                environment['XDG_CACHE_HOME'] = str(cache)
                base = [executable, '--compiler', compiler, '--timings', '--pch-default', *profiles[profile]]
                for scenario in args.scenarios.split(','):
                    # Cold discovery is measured for the baseline; flag comparisons
                    # use the same established installation and explicit rebuilds.
                    if scenario == 'cold' and profile != 'base':
                        continue
                    script.write_text(SOURCE); header.write_text('#define VALUE 1\n')
                    if scenario != 'cold':
                        measure([*base, str(script)], environment, root)
                    elapsed = []; stage_samples = {}
                    for iteration in range(args.warmups + args.samples):
                        switches = []
                        if scenario == 'cold':
                            shutil.rmtree(cache, ignore_errors=True)
                        elif scenario == 'no_pch':
                            switches = ['--no-pch', '--rebuild']
                        elif scenario == 'prepared_pch':
                            switches = ['--rebuild']
                        elif scenario == 'source_change':
                            script.write_text(SOURCE + f'\n// revision {iteration}\n')
                        elif scenario == 'header_change':
                            header.write_text(f'#define VALUE {iteration + 2}\n')
                        elif scenario != 'hit':
                            raise ValueError('unknown scenario: ' + scenario)
                        ms, stages = measure([*base, *switches, str(script)], environment, root)
                        if iteration >= args.warmups:
                            elapsed.append(ms)
                            for stage, value in stages.items():
                                stage_samples.setdefault(stage, []).append(value)
                    cache_root = cache / 'cxx_execute'
                    binaries = list((cache_root / 'binaries').glob('*.bin'))
                    row = {'compiler': compiler, 'compiler_version': version, 'profile': profile,
                           'scenario': scenario, 'command': [*base, *switches, str(script)],
                           'time_to_main_ms': summary(elapsed),
                           'stages_ms': {stage: summary(values) for stage, values in stage_samples.items()},
                           'pch_bytes': size(cache_root / 'pch'),
                           'pch_artifact_bytes': sum(p.stat().st_size for p in (cache_root / 'pch').rglob('*') if p.suffix in ('.pch', '.gch')),
                           'cache_bytes': size(cache_root),
                           'executable_bytes': max((p.stat().st_size for p in binaries), default=0)}
                    results['results'].append(row)
                    print(f'{compiler_name:8} {profile:5} {scenario:14} median={statistics.median(elapsed):9.3f} ms p95={summary(elapsed)["p95"]:9.3f} ms', flush=True)
                    args.output.parent.mkdir(parents=True, exist_ok=True)
                    args.output.write_text(json.dumps(results, indent=2) + '\n')
    print(f'Raw measurements: {args.output}')


if __name__ == '__main__':
    main()
