#!/usr/bin/env python3
"""Integration tests use real compilers, isolated configuration and private caches."""
import concurrent.futures
import hashlib
import struct
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

EXE = str(Path(sys.argv.pop(1)).resolve())
COMPILERS = [shutil.which(name) for name in ('g++', 'clang++')]
COMPILERS = [compiler for compiler in COMPILERS if compiler]


class Integration(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='cxx_execute-test-')
        self.root = Path(self.tmp.name)
        self.scripts = self.root / 'scripts'
        self.scripts.mkdir()
        self.env = dict(os.environ)
        for name in ('CXX', 'CXXFLAGS', 'CPPFLAGS', 'LDFLAGS', 'LDLIBS', 'CPATH',
                     'CPLUS_INCLUDE_PATH', 'LIBRARY_PATH', 'COMPILER_PATH',
                     'DEPENDENCIES_OUTPUT', 'SUNPRO_DEPENDENCIES'):
            self.env.pop(name, None)
        self.env.update(XDG_CACHE_HOME=str(self.root / 'cache'),
                        XDG_CONFIG_HOME=str(self.root / 'config'))

    def tearDown(self):
        self.tmp.cleanup()

    def script(self, text, name='script.cpp'):
        path = self.scripts / name
        path.write_text(text)
        return path

    def external_validation(self):
        config = self.root / 'config/cxx_execute'
        config.mkdir(parents=True, exist_ok=True)
        (config / 'config.conf').write_text('validate_external_dependencies = true\n')

    def run_script(self, compiler, path, args=(), flags=('--no-pch', '--verbose'),
                   input='', env=None, cwd=None, code=0):
        result = subprocess.run([EXE, '--compiler', compiler, *flags, str(path), *args],
                                input=input, text=True, capture_output=True,
                                env=env or self.env, cwd=cwd or self.root, timeout=90)
        self.assertEqual(result.returncode, code, result.stderr)
        return result

    def test_io_arguments_and_cache(self):
        path = self.script('''#include <iostream>
#include <string>
int main(int argc, char** argv) { std::string s; std::getline(std::cin,s);
std::cout << argv[0] << "|" << argc << "|" << argv[1] << "|" << s;
std::cerr << "program stderr"; return 17; }
''')
        for c in COMPILERS:
            with self.subTest(compiler=c):
                first = self.run_script(c, path, ['a b'], input='stdin data\n', code=17)
                second = self.run_script(c, path, ['a b'], input='other\n', code=17)
                self.assertEqual(second.stdout, f'{path}|2|a b|other')
                self.assertIn('program stderr', first.stderr)
                self.assertIn('Binary cache: HIT', second.stderr)
                self.assertIn('external validation disabled', second.stderr)
                self.assertNotIn('Compiler:', second.stderr)

    def test_source_headers_and_link_inputs(self):
        self.external_validation()
        header = self.scripts / 'value.hpp'; nested = self.scripts / 'nested.hpp'
        nested.write_text('#define VALUE 3\n'); header.write_text('#include "nested.hpp"\n')
        path = self.script('#include "value.hpp"\nint main(){return VALUE;}\n')
        for c in COMPILERS:
            with self.subTest(compiler=c):
                nested.write_text('#define VALUE 3\n')
                self.run_script(c, path, code=3)
                self.assertIn('Binary cache: HIT', self.run_script(c, path, code=3).stderr)
                nested.write_text('#define VALUE 4\n')
                self.assertIn('Binary cache: MISS', self.run_script(c, path, code=4).stderr)
                old = nested.stat()
                nested.write_text('#define VALUE 5\n'); os.utime(nested, ns=(old.st_atime_ns, old.st_mtime_ns))
                self.run_script(c, path, code=5)

    def test_default_direct_hit_and_explicit_rebuild(self):
        header = self.scripts / 'value.hpp'
        path = self.script('#include "value.hpp"\nint main(){return VALUE;}\n')
        for c in COMPILERS:
            for flags in (('--no-pch', '--verbose'),
                          ('--pch', str(header), '--verbose')):
                header.write_text('#pragma once\n#define VALUE 3\n')
                self.run_script(c, path, flags=(*flags, '--rebuild'), code=3)
                header.write_text('#pragma once\n#define VALUE 4\n')
                hit = self.run_script(c, path, flags=flags, code=3)
                self.assertIn('external validation disabled', hit.stderr)
                self.assertNotIn('Compiler:', hit.stderr)
                self.run_script(c, path, flags=(*flags, '--rebuild'), code=4)
                self.assertIn('Binary cache: HIT', self.run_script(c, path, flags=flags, code=4).stderr)
        # Source contents still invalidate even with preserved mtime.
        stamp = path.stat()
        path.write_text('#include "value.hpp"\nint main(){return 1 + 1;}\n')
        os.utime(path, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        self.assertIn('Binary cache: MISS', self.run_script(COMPILERS[0], path, code=2).stderr)

    def test_external_validation_config_precedence(self):
        header = self.scripts / 'value.hpp'
        header.write_text('#define VALUE 1\n')
        path = self.script('#include "value.hpp"\nint main(){return VALUE;}\n')
        c = COMPILERS[0]
        self.run_script(c, path, code=1)
        self.external_validation()
        header.write_text('#define VALUE 2\n')
        self.assertIn('Binary cache: MISS', self.run_script(c, path, code=2).stderr)
        local = Path(str(path) + '.cxx.conf')
        local.write_text('validate_external_dependencies = false\n')
        self.run_script(c, path, code=2)
        header.write_text('#define VALUE 3\n')
        self.assertIn('external validation disabled', self.run_script(c, path, code=2).stderr)
        local.unlink()
        self.run_script(c, path, code=3)
        local.write_text('validate_external_dependencies = "false"\n')
        self.assertIn('must be true or false', self.run_script(c, path, code=2).stderr)

    def test_direct_hit_without_installed_compiler(self):
        compiler = self.root / 'compiler'
        compiler.symlink_to(COMPILERS[0])
        path = self.script('int main(){return 0;}\n')
        self.run_script(str(compiler), path)
        compiler.unlink()
        self.assertIn('external validation disabled', self.run_script(str(compiler), path).stderr)
        self.run_script(str(compiler), path, flags=('--no-pch', '--rebuild'), code=127)

    def test_pch_reuse_rebuild_and_syntax(self):
        path = self.script('int main(){return 0;}\n')
        for c in COMPILERS:
            with self.subTest(compiler=c):
                first = self.run_script(c, path, flags=('--pch-default', '--verbose',))
                self.assertIn('PCH: MISS', first.stderr)
                self.assertIn('Binary cache: HIT', self.run_script(c, path, flags=('--pch-default', '--verbose',)).stderr)
                warm = self.run_script(c, path, flags=('--pch-default', '--verbose', '--rebuild'))
                self.assertIn('PCH: HIT', warm.stderr)
                path.write_text('int main(){ syntax error; }\n')
                bad = self.run_script(c, path, flags=('--pch-default', '--verbose',), code=1)
                self.assertIn('PCH: HIT', bad.stderr)
                self.assertNotIn('PCH rejected', bad.stderr)
                path.write_text('int main(){return 0;}\n')
                rebuilt = self.run_script(c, path, flags=('--pch-default', '--verbose', '--rebuild-pch'))
                self.assertIn('PCH: MISS', rebuilt.stderr)

    def test_pch_is_opt_in_and_cli_overrides_config(self):
        path = self.script('int main(){return 0;}\n')
        local = Path(str(path) + '.cxx.conf')
        header = self.scripts / 'prefix.hpp'
        header.write_text('#include <vector>\n')
        for c in COMPILERS:
            local.unlink(missing_ok=True)
            result = self.run_script(c, path, flags=('--verbose', '--rebuild'))
            self.assertIn('PCH: OFF', result.stderr)
            local.write_text('pch = true\npch_header = "prefix.hpp"\n')
            result = self.run_script(c, path, flags=('--verbose', '--rebuild'))
            self.assertIn('PCH: MISS', result.stderr)
            result = self.run_script(c, path, flags=('--no-pch', '--verbose', '--rebuild'))
            self.assertIn('PCH: OFF', result.stderr)
            local.write_text('pch = false\npch_header = "does-not-exist.hpp"\n')
            result = self.run_script(c, path, flags=('--pch-default', '--verbose', '--rebuild'))
            self.assertIn('PCH: MISS', result.stderr)
            self.run_script(c, path, flags=('--no-pch', '--rebuild-pch'), code=2)

    def test_custom_pch_and_corruption(self):
        self.external_validation()
        header = self.scripts / 'prefix.hpp'; header.write_text('#define VALUE 3\n')
        path = self.script('int main(){return VALUE;}\n')
        for c in COMPILERS:
            with self.subTest(compiler=c):
                header.write_text('#define VALUE 3\n')
                flags = ('--verbose', '--pch', str(header))
                self.run_script(c, path, flags=flags, code=3)
                header.write_text('#define VALUE 6\n')
                self.run_script(c, path, flags=flags, code=6)
                for artifact in (self.root / 'cache/cxx_execute/pch').rglob('*'):
                    if artifact.suffix in ('.pch', '.gch'): artifact.write_bytes(b'corrupt')
                self.run_script(c, path, flags=(*flags, '--rebuild'), code=6)

    def test_search_order_and_locations(self):
        (self.root / 'local.hpp').write_text('#define VALUE 90\n')
        (self.scripts / 'local.hpp').write_text('#define VALUE 12\n')
        path = self.script('''#!/usr/bin/env -S cxx_execute
#include "local.hpp"
#include <cstdio>
#include <source_location>
int main(){auto l=std::source_location::current();std::printf("%d|%s|%d|%s|%u",VALUE,__FILE__,__LINE__,l.file_name(),l.line());}
''', 'a "ação"\nfile.cpp')
        for c in COMPILERS:
            result = self.run_script(c, path)
            self.assertEqual(result.stdout, f'12|{path}|5|{path}|5')
            self.assertIn('Binary cache: HIT', self.run_script(c, path).stderr)

    def test_flags_config_and_environment(self):
        config = self.root / 'config/cxx_execute'; config.mkdir(parents=True)
        (config / 'config.conf').write_text('cxxflags = ["-DVALUE=1"]\npch = false\n')
        path = self.script('int main(){return VALUE;}\n')
        Path(str(path) + '.cxx.conf').write_text('cppflags = ["-UVALUE", "-DVALUE=2"]\n')
        for c in COMPILERS:
            self.run_script(c, path, flags=('--verbose',), code=2)
            environment = dict(self.env, CXXFLAGS='-UVALUE -DVALUE=3')
            self.run_script(c, path, flags=('--verbose',), env=environment, code=3)
            self.run_script(c, path, flags=('--cppflag=-UVALUE', '--cppflag=-DVALUE=4'), env=environment, code=4)
        (config / 'config.conf').write_text('unknown = true\n')
        self.run_script(COMPILERS[0], path, code=2)

    def test_failures_and_reserved_options(self):
        path = self.script('int main(){ invalid syntax }\n')
        for c in COMPILERS:
            self.run_script(c, path, code=1)
            self.run_script(c, path, flags=('--cxxflag=-o',), code=2)
            environment = dict(self.env, CXXFLAGS='"unterminated')
            self.run_script(c, path, env=environment, code=2)
        self.run_script('/nonexistent/compiler', path, code=127)
        path.write_text('extern int missing(); int main(){return missing();}\n')
        self.run_script(COMPILERS[0], path, code=1)

    def test_concurrency_and_clean(self):
        path = self.script('int main(){return 0;}\n')
        for c in COMPILERS:
            with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
                results = list(pool.map(lambda _: self.run_script(c, path), range(6)))
            self.assertEqual(sum('Compiling...' in r.stderr for r in results), 1)
        stats = subprocess.run([EXE, 'cache', 'stats'], env=self.env, text=True, capture_output=True)
        self.assertEqual(stats.returncode, 0, stats.stderr)
        self.assertIn('Total:', stats.stdout)
        clean = subprocess.run([EXE, 'cache', 'clean'], env=self.env, capture_output=True)
        self.assertEqual(clean.returncode, 0)
        self.assertFalse(list((self.root / 'cache/cxx_execute/binaries').glob('*.bin')))

    def test_negative_include_query_bypasses_cache(self):
        path = self.script('#if __has_include("optional.hpp")\n#include "optional.hpp"\n#else\n#define VALUE 1\n#endif\nint main(){return VALUE;}\n')
        for c in COMPILERS:
            optional = self.scripts / 'optional.hpp'; optional.unlink(missing_ok=True)
            result = self.run_script(c, path, code=1)
            self.assertIn('BYPASS', result.stderr)
            optional.write_text('#define VALUE 2\n')
            self.run_script(c, path, code=2)

    def test_shebang_and_program_options(self):
        bindir = self.root / 'bin'; bindir.mkdir(); (bindir / 'cxx_execute').symlink_to(EXE)
        path = self.script('#!/usr/bin/env -S cxx_execute --no-pch\n#include <cstring>\nint main(int n,char** a){return n==2 && std::strcmp(a[1],"--version")==0 ? 7:8;}\n')
        path.chmod(0o700)
        for c in COMPILERS:
            environment = dict(self.env, CXX=c, PATH=str(bindir) + ':' + self.env['PATH'])
            result = subprocess.run([str(path), '--version'], env=environment, capture_output=True)
            self.assertEqual(result.returncode, 7, result.stderr)

    def test_static_library_change_and_link_only_flags(self):
        self.external_validation()
        library_source = self.scripts / 'library.cpp'
        archive = self.scripts / 'libvalue.a'
        path = self.script('extern int value(); int main(){return value();}\n')
        for c in COMPILERS:
            for value in (9, 10):
                library_source.write_text(f'int value(){{return {value};}}\n')
                subprocess.run([c, '-c', str(library_source), '-o', str(self.scripts / 'library.o')], check=True)
                subprocess.run(['ar', 'rcs', str(archive), str(self.scripts / 'library.o')], check=True)
                flags = ('--verbose', '--no-pch', '--lib', str(archive))
                self.run_script(c, path, flags=flags, code=value)
                self.assertIn('Binary cache: HIT', self.run_script(c, path, flags=flags, code=value).stderr)
        path.write_text('int main(){return 0;}\n')
        prefix = self.scripts / 'prefix.hpp'; prefix.write_text('#include <vector>\n')
        for c in COMPILERS:
            flags = ('--verbose', '--pch', str(prefix))
            self.run_script(c, path, flags=flags)
            changed = self.run_script(c, path, flags=(*flags, '--ldflag=-Wl,--as-needed'))
            self.assertIn('PCH: HIT', changed.stderr)
            self.assertIn('Binary cache: MISS', changed.stderr)

    def test_signals_pid_and_clean_running_executable(self):
        path = self.script('#include <cstdio>\n#include <unistd.h>\nint main(){std::printf("%d\\n",getpid());std::fflush(stdout);pause();}\n')
        p = subprocess.Popen([EXE, '--compiler', COMPILERS[0], '--no-pch', str(path)],
                             env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            self.assertEqual(int(p.stdout.readline()), p.pid)
            binaries = list((self.root / 'cache/cxx_execute/binaries').glob('*.bin'))
            self.assertEqual(len(binaries), 1)
            subprocess.run([EXE, 'cache', 'clean'], env=self.env, check=True)
            self.assertTrue(binaries[0].exists(), 'clean must skip a running executable')
            p.send_signal(signal.SIGTERM)
            p.communicate(timeout=10)
            self.assertEqual(p.returncode, -signal.SIGTERM)
        finally:
            if p.poll() is None:
                p.kill()
            p.communicate()

    def test_no_compiler_process_on_cache_hit(self):
        tracer = shutil.which('strace')
        if not tracer:
            self.skipTest('strace unavailable')
        path = self.script('int main(){return 0;}\n')
        self.run_script(COMPILERS[0], path)
        trace = self.root / 'trace.log'
        result = subprocess.run([tracer, '-f', '-e', 'trace=%file', '-o', str(trace),
                                 EXE, '--compiler', COMPILERS[0], '--no-pch', '--verbose', str(path)],
                                env=self.env, cwd=self.root, capture_output=True, text=True)
        if 'Operation not permitted' in result.stderr:
            self.skipTest('ptrace unavailable in this sandbox')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('Binary cache: HIT', result.stderr)
        lines = trace.read_text().splitlines()
        self.assertNotIn('/usr/include', trace.read_text())
        self.assertNotIn('/metadata/compiler-', trace.read_text())
        self.assertNotIn('/metadata/bin-', trace.read_text())
        self.assertEqual(sum('execve(' in line for line in lines), 1, lines)
        self.assertEqual(sum('execveat(' in line for line in lines), 1, lines)

    def test_new_header_shadows_previous_search_result(self):
        self.external_validation()
        first = self.scripts / 'first'; second = self.scripts / 'second'
        first.mkdir(); second.mkdir(); (second / 'select.hpp').write_text('#define VALUE 1\n')
        path = self.script('#include <select.hpp>\nint main(){return VALUE;}\n')
        flags = ('--no-pch', '--verbose', '--cppflag=-I' + str(first), '--cppflag=-I' + str(second))
        for c in COMPILERS:
            (first / 'select.hpp').unlink(missing_ok=True)
            self.run_script(c, path, flags=flags, code=1)
            (first / 'select.hpp').write_text('#define VALUE 2\n')
            result = self.run_script(c, path, flags=flags, code=2)
            self.assertIn('Binary cache: MISS', result.stderr)

    def test_cache_security_and_incomplete_artifact(self):
        path = self.script('int main(){return 0;}\n')
        self.run_script(COMPILERS[0], path)
        binary = next((self.root / 'cache/cxx_execute/binaries').glob('*.bin'))
        binary.write_bytes(b'partial')
        self.run_script(COMPILERS[0], path)
        directory = self.root / 'cache/cxx_execute'
        directory.chmod(0o777)
        result = self.run_script(COMPILERS[0], path, code=2)
        self.assertIn('unsafe cache directory', result.stderr)
        directory.chmod(0o700)
        binary.unlink()
        victim = self.root / 'victim'; victim.write_text('untouched')
        binary.symlink_to(victim)
        self.run_script(COMPILERS[0], path)
        self.assertEqual(victim.read_text(), 'untouched')

    def test_cppflags_forced_header_and_cxx_extra_arguments(self):
        forced = self.scripts / 'forced header.hpp'; forced.write_text('#define VALUE 13\n')
        path = self.script('int main(){return VALUE;}\n')
        for c in COMPILERS:
            environment = dict(self.env, CPPFLAGS=f'-include "{forced}"')
            self.run_script(c, path, env=environment, code=13)
            environment = dict(self.env, CXX=f'"{c}" -DVALUE=14')
            result = subprocess.run([EXE, '--no-pch', str(path)], env=environment,
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 14, result.stderr)

    def test_forced_declarations_and_pthread_with_pch(self):
        forced = self.scripts / 'forced.hpp'
        forced.write_text('inline int value(){return 19;}\n')
        path = self.script('int main(){return value();}\n')
        for c in COMPILERS:
            environment = dict(self.env, CPPFLAGS=f'-include "{forced}"', LDLIBS='-pthread')
            self.run_script(c, path, flags=('--pch-default', '--verbose',), env=environment, code=19)
            result = self.run_script(c, path, flags=('--pch-default', '--verbose', '--rebuild'), env=environment, code=19)
            self.assertIn('PCH: HIT', result.stderr)

    def test_compiler_rejects_incompatible_pch_and_recovers_once(self):
        # Replace the artifact with a real, incompatible PCH and update only its
        # integrity record. This exercises compiler rejection, not hash failure.
        def unpack(data):
            fields = []
            while data:
                length = struct.unpack('<Q', data[:8])[0]
                fields.append(data[8:8 + length]); data = data[8 + length:]
            return fields
        def pack(fields):
            return b''.join(struct.pack('<Q', len(f)) + f for f in fields)
        prefix = self.scripts / 'prefix.hpp'; prefix.write_text('#include <vector>\n')
        path = self.script('int main(){return 0;}\n')
        for c in COMPILERS:
            flags = ('--verbose', '--pch', str(prefix))
            first = self.run_script(c, path, flags=flags)
            candidates = list((self.root / 'cache/cxx_execute/pch').glob('*/manifest'))
            metadata = max(candidates, key=lambda p: p.stat().st_mtime_ns)
            artifact = next(p for p in metadata.parent.iterdir() if p.suffix in ('.pch', '.gch'))
            subprocess.run([c, '-std=c++23', '-O2', '-x', 'c++-header',
                            str(metadata.parent / 'source.hpp'), '-o', str(artifact)], check=True)
            artifact.chmod(0o600)
            data = unpack(metadata.read_bytes())
            for i in range(2, len(data)):
                record = unpack(data[i])
                if record[0] == b'f' and record[1].decode() == str(artifact):
                    st = artifact.stat()
                    record[2] = pack([str(v).encode() for v in (st.st_dev, st.st_ino, st.st_size,
                        st.st_mode, st.st_mtime_ns // 10**9, st.st_mtime_ns % 10**9,
                        st.st_ctime_ns // 10**9, st.st_ctime_ns % 10**9)])
                    record[4] = hashlib.sha256(artifact.read_bytes()).hexdigest().encode()
                    data[i] = pack(record)
            metadata.write_bytes(pack(data))
            result = self.run_script(c, path, flags=(*flags, '--rebuild'))
            self.assertEqual(result.stderr.count('PCH rejected'), 1, result.stderr)

    def test_compiler_identity_change_and_cache_quota(self):
        self.external_validation()
        # Change the actual ELF bytes while retaining a working GCC driver.
        if not shutil.which('g++'):
            self.skipTest('GCC-specific relocation test requires g++')
        compiler = self.root / 'g++'
        shutil.copy2(COMPILERS[0], compiler)
        helper = subprocess.check_output([COMPILERS[0], '-print-prog-name=cc1plus'], text=True).strip()
        runtime = subprocess.check_output([COMPILERS[0], '-print-file-name=crtbegin.o'], text=True).strip()
        environment = dict(self.env, COMPILER_PATH=str(Path(helper).resolve().parent), LIBRARY_PATH=str(Path(runtime).resolve().parent))
        path = self.script('int main(){return 0;}\n')
        self.run_script(str(compiler), path, env=environment)
        self.assertIn('Binary cache: HIT', self.run_script(str(compiler), path, env=environment).stderr)
        with compiler.open('ab') as output:
            output.write(b'cxx_execute identity test')
        result = self.run_script(str(compiler), path, env=environment)
        self.assertIn('Binary cache: MISS', result.stderr)
        cache = self.root / 'cache/cxx_execute'
        orphan = cache / 'temporary/job-abandoned'; orphan.mkdir()
        (orphan / '.lease').touch(); (orphan / 'partial').write_bytes(b'partial')
        subprocess.run([EXE, 'cache', 'clean'], env=self.env, check=True)
        self.assertFalse(orphan.exists())
        self.assertFalse(list((cache / 'metadata').iterdir()))

    def test_space_directory_relative_name_environment_and_permissions(self):
        directory = self.root / 'directory with spaces'; directory.mkdir()
        (directory / 'local.hpp').write_text('#define VALUE 7\n')
        path = directory / '-ação.cpp'
        path.write_text('#include "local.hpp"\n#include <cstdlib>\n#include <cstdio>\n#include <unistd.h>\nint main(){char cwd[4096];getcwd(cwd,sizeof cwd);std::printf("%s|%s|%d",cwd,std::getenv("SCRIPT_TEST_ENV"),VALUE);}\n')
        environment = dict(self.env, SCRIPT_TEST_ENV='preserved')
        for c in COMPILERS:
            result = subprocess.run([EXE, '--compiler', c, '--no-pch', '--', path.name],
                cwd=directory, env=environment, text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, f'{directory}|preserved|7')
        if os.geteuid() != 0:
            path.chmod(0)
            try:
                self.run_script(COMPILERS[0], path, code=2)
            finally:
                path.chmod(0o600)

    def test_library_search_paths_in_compile_flags(self):
        self.external_validation()
        first = self.root / 'first library'; second = self.root / 'second library'
        first.mkdir(); second.mkdir()
        source = self.root / 'lib.cpp'; obj = self.root / 'lib.o'
        path = self.script('extern int value(); int main(){return value();}\n')
        for c in COMPILERS:
            (first / 'libvalue.a').unlink(missing_ok=True)
            flags = ('--no-pch', '--verbose', '--cxxflag=-L' + str(first),
                     '--cxxflag=-L' + str(second), '--lib=-lvalue')
            for directory, value in ((second, 1), (first, 2)):
                source.write_text(f'int value(){{return {value};}}\n')
                subprocess.run([c, '-c', str(source), '-o', str(obj)], check=True)
                subprocess.run(['ar', 'rcs', str(directory / 'libvalue.a'), str(obj)], check=True)
                result = self.run_script(c, path, flags=flags, code=value)
                self.assertIn('Binary cache: MISS', result.stderr)

    def test_pch_relative_search_paths_follow_cwd(self):
        prefix = self.scripts / 'prefix.hpp'; prefix.write_text('#include <value.hpp>\n')
        path = self.script('int main(){return VALUE;}\n')
        flags = ('--verbose', '--pch', str(prefix), '--cppflag=-Iinclude')
        for index in (1, 2):
            directory = self.root / str(index); (directory / 'include').mkdir(parents=True)
            (directory / 'include/value.hpp').write_text(f'#define VALUE {index}\n')
        for c in COMPILERS:
            for index in (1, 2):
                self.run_script(c, path, flags=flags, cwd=self.root / str(index), code=index)

    def test_clean_during_distinct_compilations(self):
        paths = [self.script(f'int main(){{return {i};}}\n', f'parallel-{i}.cpp') for i in range(4)]
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            futures = [pool.submit(self.run_script, COMPILERS[0], path, code=i) for i, path in enumerate(paths)]
            while not all(f.done() for f in futures):
                result = subprocess.run([EXE, 'cache', 'clean'], env=self.env, capture_output=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                time.sleep(0.05)
            for future in futures:
                future.result()

    def test_clang_implicit_configuration_disables_reuse(self):
        self.external_validation()
        original = shutil.which('clang++')
        if not original:
            self.skipTest('Clang required')
        directory = self.root / 'toolchain/bin'; directory.mkdir(parents=True)
        compiler = directory / 'clang++'; shutil.copy2(original, compiler)
        library = str(Path(original).resolve().parent.parent / 'lib')
        environment = dict(self.env, LD_LIBRARY_PATH=library + ':' + self.env.get('LD_LIBRARY_PATH', ''))
        path = self.script('#ifndef VALUE\n#define VALUE 1\n#endif\nint main(){return VALUE;}\n')
        self.run_script(str(compiler), path, env=environment, code=1)
        self.assertIn('Binary cache: HIT', self.run_script(str(compiler), path, env=environment, code=1).stderr)
        config = directory / 'clang++.cfg'
        for value in (2, 3):
            config.write_text(f'-DVALUE={value}\n')
            result = self.run_script(str(compiler), path, env=environment, code=value)
            self.assertIn('BYPASS', result.stderr)

    def test_compilation_interruption_does_not_publish(self):
        # A controlled wrapper delays a real GCC invocation; no compiler behavior is mocked.
        wrapper = self.root / 'compiler-wrapper'
        marker = self.root / 'started'
        wrapper.write_text('#!/usr/bin/python3\nimport os,sys,time\n'
                           f'open({str(marker)!r},"w").close()\ntime.sleep(30)\n'
                           f'os.execv({COMPILERS[0]!r},[{COMPILERS[0]!r}]+sys.argv[1:])\n')
        wrapper.chmod(0o700)
        path = self.script('int main(){return 0;}\n')
        p = subprocess.Popen([EXE, '--compiler', str(wrapper), '--no-pch', str(path)],
                             env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            deadline = time.monotonic() + 10
            while not marker.exists() and time.monotonic() < deadline:
                time.sleep(0.02)
            self.assertTrue(marker.exists())
            p.terminate(); p.communicate(timeout=5)
            self.assertEqual(p.returncode, 128 + signal.SIGTERM)
            self.assertFalse(list((self.root / 'cache/cxx_execute/binaries').glob('*.bin')))
            self.run_script(COMPILERS[0], path)
        finally:
            if p.poll() is None:
                p.kill(); p.communicate()


if __name__ == '__main__':
    if not COMPILERS:
        raise SystemExit('GCC or Clang is required for integration tests')
    print('Real compiler integration:', ', '.join(COMPILERS), flush=True)
    unittest.main(verbosity=2)
