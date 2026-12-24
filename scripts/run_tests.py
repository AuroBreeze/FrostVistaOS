#!/usr/bin/env python3
"""
run_tests.py — Run all FrostVistaOS test cases in QEMU and check results.

Usage (from project root):
  ./scripts/run_tests.py                          # run all tests
  ./scripts/run_tests.py -a riscv -t brk           # select architecture
  ./scripts/run_tests.py -a loongarch -t argc      # LoongArch regression test
  ./scripts/run_tests.py -t brk                   # single test
  ./scripts/run_tests.py -b bare -T 20            # bare boot, 20s timeout
  ./scripts/run_tests.py -v                       # verbose (print QEMU output live)
  ./scripts/run_tests.py --list                   # list available tests
  ./scripts/run_tests.py --check logs/            # re-parse existing logs only
  ./scripts/run_tests.py --skip-kernel            # skip kernel rebuild
"""

import argparse
import os
import re
import select
import signal
import subprocess
import sys
import time
from pathlib import Path

# ── colour helpers ──────────────────────────────────────────────────


class Col:
    GREEN = '\033[0;32m'
    RED = '\033[0;31m'
    YELLOW = '\033[0;33m'
    CYAN = '\033[0;36m'
    NC = '\033[0m'

# ── test list ───────────────────────────────────────────────────────

COMMON_TESTS = [
    "time",
    "brk",
    "fork",
    "cow",
    "wait",
    "sys_write",
    "sys_misc",
    "sys_pipe",
    "ppoll",
    "set_tid_address",
    "signal",
    "sigtimedwait",
    "prlimit64",
    "fault_signal",
    "getuid",
    "gettid",
    "argc",
    "execv",
    "execve_dyn",
    "io",
    "vfs",
    "final",
    "lazy_copy",
    "mmap",
    "mmap_execve",
    "mmap_fork",
    "mmap_lazy",
    "while",
]

EASYFS_TESTS = [
    "pci_irq",
    "user_apps",
    "fvsh_script",
    "open",
    "easyfs_maxfile",
    "easyfs_indirect",
    "easyfs_double_indirect",
    "easyfs_itrunc",
    "easyfs_unlink",
    "easyfs_mkdir",
    "easyfs",
    "easyfs_offset",
    "easyfs_dirent",
    "easyfs_path",
    "fstat",
    "utimensat" ,
    "mmap_exit",
    "mmap_file",
    "vfs_read",
    "procfs",
]

EXT4_TESTS = [
    "mmap_overlay",
    "utimensat" ,
    "procfs" ,
    "backend",
    "runner",
    "tmpfs",
    "overlay",
]

TESTS_BY_ROOTFS = {
    'easyfs': COMMON_TESTS + EASYFS_TESTS,
    'ext4': COMMON_TESTS + EXT4_TESTS,
    # Both architectures can explicitly run common tests without a disk.
    'tmpfs': COMMON_TESTS,
}

ALL_TESTS = COMMON_TESTS + EASYFS_TESTS + EXT4_TESTS

# Share the runtime and filesystem tests across architectures.
# The PCI IRQ regression targets the LoongArch PCI transport; RISC-V uses MMIO.
AUTOMATED_TESTS = frozenset(ALL_TESTS)
ARCH_TEST_EXCLUSIONS = {
    'riscv': frozenset({'pci_irq'}),
}

MANUAL_TESTS = {
    "echo",
    "fvsh",
    "init",
}

ARCHES = ('riscv', 'loongarch')

# ── result pattern ──────────────────────────────────────────────────

SUCCESS_STATUSES = ('PASS', 'PASS_EXPECTED_LOG', 'EXPECTED_FAIL')
RESULT_RE = re.compile(r'^=== (PASS|FAIL):\s*(.+?)\s*===$')
PANIC_RE = re.compile(r'\bpanic\b', re.IGNORECASE)
LOG_ERROR_RE = re.compile(r'\[\s*ERROR\s*\]')
LOG_WARN_RE = re.compile(r'\[\s*WARN\s*\]')
DIAG_RE = re.compile(r'\[\s*(ERROR|WARN)\s*\]')

EXPECTED_DIAGNOSTICS = {
    'procfs': [
        r'sys_write: file \d+ not writable',
        r'sys_write: file \d+ has no write op',
    ],
    # Negative syscall tests intentionally pass bad user pointers/fds.  These
    # logs are expected only for the named test; any new WARN/ERROR still fails.
    'sys_write': [
        r'Access Violation: va 0x0+ is in unmapped space',
        r'copyin: pte not valid or lack permissions',
        r'sys_write: copyin failed',
    ],
    'sys_misc': [
        r'Access Violation: va 0x0+ is in unmapped space',
        r'copyout: pte not valid or lack permissions',
        r'sys_dup3: oldfd=-1 is not valid',
        r'sys_dup3: newfd=\d+ is the same as oldfd=\d+',
        r'sys_dup3: flags=1 is not supported',
    ],
    'sys_pipe': [
        r'Access Violation: va 0x0+ is in unmapped space',
        r'pipe2: flags not supported',
        r'copyin: pte not valid or lack permissions',
        r'copyout: pte not valid or lack permissions',
        r'copyout failed',
        r'sys_read: file \d+ not readable',
        r'sys_write: file \d+ not writable',
    ],
    'io': [
        r'sys_write: file \d+ not open',
        r'sys_read: file \d+ not open',
    ],
    'vfs': [
        r'sys_write: file \d+ not writable',
    ],
    'easyfs_offset': [
        r'sys_read: read op failed',
    ],
    'execve_dyn': [
        r'exec: interpreter not found: /no-such-interp\.elf',
        r'exec: interpreter /n2-interp\.elf is not ET_DYN',
        r'exec: more than one PT_INTERP',
        r'exec: interpreter /n4-interp\.elf has its own PT_INTERP',
        r'exec: bad PT_INTERP size 129',
        r'exec: overlapping PT_LOAD segments',
        r'exec: wrong e_machine: 39321',
        r'exec: magic number is not ELF_MAGIC',
        r'exec: image does not fit below the user stack',
        r'exec: program header table is not mapped',
        r'exec: interpreter entry is outside its mapping',
        r'exec: interpreter bias underflows',
    ],
    'prlimit64': [
        r'exec: stack rlimit is zero',
    ],
    'mmap_execve': [
        r'exec: namei failed, path: /missing-exec-target',
    ],
    'fvsh_script': [
        r'exec: namei failed, path: echo',
    ],
    'fault_signal': [
        r'unrecoverable user page fault',
    ],
}

# Architecture-specific diagnostics use separate expectations because the
# same test may exercise different page-fault reporting paths per target.
ARCH_EXPECTED_DIAGNOSTICS = {
    'riscv': {
        'ppoll': [r'copyout: pte not valid or lack permissions'],
        'mmap': [
            r'user page fault: tval=0x[0-9a-f]+ stack_bottom: 0x[0-9a-f]+',
        ],
        'mmap_execve': [
            r'user page fault: tval=0x[0-9a-f]+ stack_bottom: 0x[0-9a-f]+',
        ],
        'mmap_exit': [
            r'user page fault: tval=0x[0-9a-f]+ stack_bottom: 0x[0-9a-f]+',
        ],
        'mmap_file': [
            r'user page fault: tval=0x[0-9a-f]+ stack_bottom: 0x[0-9a-f]+',
        ],
        'mmap_fork': [
            r'user page fault: tval=0x[0-9a-f]+ stack_bottom: 0x[0-9a-f]+',
        ],
        'mmap_lazy': [
            r'user page fault: tval=0x[0-9a-f]+ stack_bottom: 0x[0-9a-f]+',
        ],
    },
    'loongarch': {
        'ppoll': [r'copyout: invalid or non-writable user page'],
        'sys_write': [
            r'copyin: invalid or non-readable user page',
        ],
        'sys_pipe': [
            r'copyin: invalid or non-readable user page',
        ],
        'fault_signal': [
            r'user page fault: badv=0x[0-9a-f]+ stack_bottom: 0x[0-9a-f]+',
            r'User page fault: ecode=\d+ badv=0x[0-9a-f]+',
        ],
    },
}

EXPECTED_DIAGNOSTIC_COUNTS = {
    'ppoll': {
        r'copyout: pte not valid or lack permissions': 1,
        r'copyout: invalid or non-writable user page': 1,
    },
    'sys_pipe': {
        r'Access Violation: va 0x0+ is in unmapped space': 3,
        r'pipe2: flags not supported': 1,
        r'copyin: pte not valid or lack permissions': 1,
        r'copyout: pte not valid or lack permissions': 2,
        r'copyout failed': 1,
        r'sys_read: file \d+ not readable': 1,
        r'sys_write: file \d+ not writable': 1,
    },
}

EXPECTED_EXT4_READONLY_FAILURES = {
    'easyfs': [r'FAIL: test_file_create_read: create regular file'],
    'easyfs_dirent': [r'FAIL: test_dirent_create_multiple: create /a'],
    'easyfs_double_indirect': [
        r'FAIL: test_double_indirect_write: create hugefile',
    ],
    'easyfs_indirect': [r'FAIL: test_indirect_write: create bigfile'],
    'easyfs_itrunc': [
        r'FAIL: test_itrunc_single_indirect: create single test file',
    ],
    'easyfs_maxfile': [r'FAIL: test_maxfile_write: create maxfile'],
    'easyfs_mkdir': [
        r'FAIL: test_mkdir_basic: mkdir should create an empty directory',
    ],
    'easyfs_offset': [r'FAIL: test_lseek_basic: create offset test file'],
    'easyfs_path': [
        r'FAIL: test_create_under_file_fails: create regular file /alpha',
    ],
    'easyfs_unlink': [
        r'FAIL: test_unlink_regular_file: O_CREAT should create file to unlink',
    ],
    'fstat': [r'FAIL: fstat: should create fstat test file'],
    'fvsh_script': [r'FAIL: fvsh_script: open output redirection'],
    'mmap_exit': [
        r'FAIL: create_exit_mmap_file: should create exit mmap backing file',
    ],
    'mmap_file': [r'FAIL: create_mmap_file: should create mmap backing file'],
    'open': [r'FAIL: open: O_CREAT should create a missing file'],
}


def check_output(text):
    passed = []
    failed = []
    for line in text.splitlines():
        m = RESULT_RE.match(line.strip())
        if not m:
            continue
        status, name = m.group(1), m.group(2)
        if status == 'PASS':
            passed.append(name)
        else:
            failed.append(name)
    return passed, failed


def diagnostic_lines(text):
    return [line.strip() for line in text.splitlines() if DIAG_RE.search(line)]


def unexpected_diagnostics(text, test, arch=None):
    expected = EXPECTED_DIAGNOSTICS.get(test, [])[:]
    expected.extend(ARCH_EXPECTED_DIAGNOSTICS.get(arch, {}).get(test, []))
    expected_counts = EXPECTED_DIAGNOSTIC_COUNTS.get(test, {})
    seen_counts = {pattern: 0 for pattern in expected_counts}
    unexpected = []
    for line in diagnostic_lines(text):
        matched = None
        for pattern in expected:
            if re.search(pattern, line):
                matched = pattern
                break
        if matched is None:
            unexpected.append(line)
            continue
        if matched in expected_counts:
            seen_counts[matched] += 1
            if seen_counts[matched] > expected_counts[matched]:
                unexpected.append(line)
    return unexpected


def expected_ext4_readonly_failure(text, test):
    for pattern in EXPECTED_EXT4_READONLY_FAILURES.get(test, []):
        if re.search(pattern, text):
            return True
    return False


# ── helpers ──────────────────────────────────────────────────────────


def _to_str(s):
    """Convert None/bytes/str to str."""
    if s is None:
        return ''
    if isinstance(s, bytes):
        return s.decode('utf-8', errors='replace')
    return str(s)


def strip_ansi(s):
    s = _to_str(s)
    return re.sub(r'\x1b\[[0-9;]*m', '', s)


def kill_stale_qemu(arch):
    """Kill leftover QEMU for the selected architecture."""
    qemu_name = {
        'riscv': 'qemu-system-riscv64',
        'loongarch': 'qemu-system-loongarch64',
    }[arch]
    try:
        subprocess.run(['pkill', '-9', '-f', qemu_name],
                       capture_output=True, timeout=5)
    except Exception:
        pass
    time.sleep(0.3)  # let the kernel release the file lock


def _make(*args, arch=None, cwd=None, timeout=None):
    """Run a make command, return (rc, stdout, stderr)."""
    cmd = ['make']
    if arch is not None:
        cmd.append(f'ARCH={arch}')
    cmd.extend(args)
    try:
        cp = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            errors='replace',
            cwd=cwd or PROJ_ROOT,
            timeout=timeout,
        )
        return cp.returncode, cp.stdout, cp.stderr
    except subprocess.TimeoutExpired as e:
        return -1, (e.stdout or ''), (e.stderr or '')


def classify(text, test, rootfs=None, arch=None):
    """Return PASS / PASS_EXPECTED_LOG / EXPECTED_FAIL / PASS_WARN / PASS_ERROR / FAIL / UNCERTAIN."""
    clean = strip_ansi(text)

    passed, failed = check_output(clean)
    unexpected = unexpected_diagnostics(clean, test, arch)
    if failed:
        if rootfs == 'ext4' and expected_ext4_readonly_failure(clean, test):
            return 'EXPECTED_FAIL'
        return 'FAIL'
    if PANIC_RE.search(clean):
        return 'FAIL'
    if passed:
        if not unexpected and diagnostic_lines(clean):
            return 'PASS_EXPECTED_LOG'
        if any(LOG_ERROR_RE.search(line) for line in unexpected):
            return 'PASS_ERROR'
        if any(LOG_WARN_RE.search(line) for line in unexpected):
            return 'PASS_WARN'
        return 'PASS'

    if any(LOG_ERROR_RE.search(line) for line in unexpected):
        return 'FAIL'
    if any(LOG_WARN_RE.search(line) for line in unexpected):
        return 'UNCERTAIN_WARN'

    return 'UNCERTAIN'


def log_test_name(path):
    """Recover test name from <arch>_<test>_<boot>.log.

    The old <test>_<boot>.log format remains accepted for existing logs.
    """
    stem = path.stem
    for boot in ('opensbi', 'bare'):
        suffix = f'_{boot}'
        if stem.endswith(suffix):
            stem = stem[:-len(suffix)]
            break
    for arch in ARCHES:
        prefix = f'{arch}_'
        if stem.startswith(prefix):
            return stem[len(prefix):]
    return stem


def log_arch(path):
    """Recover architecture from <arch>_<test>_<boot>.log when present."""
    stem = path.stem
    for arch in ARCHES:
        if stem.startswith(f'{arch}_'):
            return arch
    return None


def kernel_target(arch):
    """Return the architecture-specific kernel ELF Make target."""
    return str(Path('build') / arch / 'kernel.elf')


def log_path_for(log_dir, arch, test, boot):
    """Return a collision-free log path for one architecture/configuration."""
    return log_dir / f'{arch}_{test}_{boot}.log'


# ── build steps ──────────────────────────────────────────────────────


def build_kernel(arch, boot, fs_list, rootfs, log_level):
    """Build the architecture-specific kernel ELF once with the config.

    Note: do not use 'make all' here - its recipe hardcodes
    FS_LIST="ext4 devtmpfs" (build.mk), which would drop tmpfs from the
    link. Building the target directly keeps the caller's FS_LIST.
    """
    print(f"  Building kernel [{arch}/{boot}] ... ", end='', flush=True)
    rc, out, err = _make(
        '-B',
        kernel_target(arch),
        f'BOOT={boot}',
        f'FS_LIST={fs_list}',
        f'ROOTFS={rootfs}',
        f'LOG={log_level}',
        arch=arch,
    )
    if rc != 0:
        print(f'{Col.RED}FAIL{Col.NC}')
        tail = (err + out)[-800:]
        print(tail)
        return False
    print(f'{Col.GREEN}OK{Col.NC}')
    return True


def build_test_and_relink(arch, test, boot, fs_list, rootfs, log_level):
    """Build a test binary, then relink the selected architecture's kernel."""
    rc, out, err = _make(
        'build_test',
        f'TEST={test}',
        arch=arch,
    )
    if rc != 0:
        return False, out, err

    # force recompilation of exec.c (which #includes init_code.h)
    os.utime(str(PROJ_ROOT / 'kernel' / 'core' / 'exec.c'), None)

    rc, out, err = _make(
        '-B',
        kernel_target(arch),
        f'BOOT={boot}',
        f'FS_LIST={fs_list}',
        f'ROOTFS={rootfs}',
        'BUILD=release',
        f'LOG={log_level}',
        arch=arch,
    )
    return rc == 0, out, err


# ── QEMU execution ──────────────────────────────────────────────────


def run_qemu(arch, boot, fs_list, rootfs, log_level, timeout, verbose=False,
             test=None):
    """Spawn QEMU via 'make run'.  Returns (rc, stdout, stderr) or raises TimeoutExpired."""
    cmd = [
        'make', f'ARCH={arch}', 'run',
        f'BOOT={boot}',
        f'FS_LIST={fs_list}',
        f'ROOTFS={rootfs}',
        'BUILD=release',
        f'LOG={log_level}',
    ]
    if test is not None:
        cmd.append(f'TEST={test}')
    if test == 'fvsh_script':
        proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            cwd=PROJ_ROOT,
        )
        output = bytearray()
        deadline = time.time() + timeout
        ctrl_c_sent = False

        try:
            while proc.poll() is None:
                remaining = deadline - time.time()
                if remaining <= 0:
                    raise subprocess.TimeoutExpired(cmd, timeout,
                                                    output=bytes(output))

                ready, _, _ = select.select([proc.stdout], [], [],
                                            min(0.1, remaining))
                if not ready:
                    continue

                chunk = os.read(proc.stdout.fileno(), 4096)
                if not chunk:
                    continue
                output.extend(chunk)
                if verbose:
                    sys.stdout.write(chunk.decode('utf-8', errors='replace'))
                    sys.stdout.flush()

                if not ctrl_c_sent and b'FVSH_CTRL_C_READY' in output:
                    proc.stdin.write(b'\x03')
                    proc.stdin.flush()
                    ctrl_c_sent = True

            output.extend(proc.stdout.read() or b'')
            return proc.returncode, output.decode('utf-8', errors='replace'), ''
        except subprocess.TimeoutExpired:
            kill_stale_qemu(arch)
            raise

    stdout_arg = None if verbose else subprocess.PIPE
    stderr_arg = None if verbose else subprocess.PIPE

    try:
        cp = subprocess.run(
            cmd,
            stdout=stdout_arg,
            stderr=stderr_arg,
            text=True,
            errors='replace',
            cwd=PROJ_ROOT,
            timeout=timeout,
        )
        out = (cp.stdout or '')
        err = (cp.stderr or '')
        return cp.returncode, out, err
    except subprocess.TimeoutExpired as e:
        # QEMU didn't exit — kill every remaining instance
        kill_stale_qemu(arch)
        raise


# ── test runner ──────────────────────────────────────────────────────


def run_one_test(arch, test, boot, fs_list, rootfs, log_level, timeout, verbose,
                 log_dir):
    """Build + run a single test. Returns (status, duration, log_path)."""
    start = time.time()

    ok, bout, berr = build_test_and_relink(
        arch, test, boot, fs_list, rootfs, log_level,
    )
    if not ok:
        dur = time.time() - start
        log_path = log_path_for(log_dir, arch, test, boot)
        log_path.write_text(strip_ansi(_to_str(bout) + _to_str(berr)))
        return ('BUILD_FAIL', dur, log_path)

    combined = ''
    try:
        rc, sout, serr = run_qemu(
            arch, boot, fs_list, rootfs, log_level, timeout, verbose, test,
        )
        combined = _to_str(sout) + _to_str(serr)
        dur = time.time() - start

        status = classify(combined, test, rootfs, arch)

        # quick failure: QEMU couldn't even start (disk lock etc.).  Test
        # markers win over QEMU's shutdown exit status.
        if status == 'UNCERTAIN' and rc != 0 and dur < 2:
            log_path = log_path_for(log_dir, arch, test, boot)
            log_path.write_text(strip_ansi(combined))
            return ('LAUNCH_FAIL', dur, log_path)
    except subprocess.TimeoutExpired as e:
        dur = time.time() - start
        combined = _to_str(getattr(e, 'stdout', None))
        combined += _to_str(getattr(e, 'stderr', None))
        if not combined:
            combined = _to_str(getattr(e, 'output', None))
        status = classify(combined, test, rootfs, arch)
        if status == 'UNCERTAIN':
            status = 'TIMEOUT'

    log_path = log_path_for(log_dir, arch, test, boot)
    log_path.write_text(strip_ansi(combined))
    return (status, dur, log_path)


# ── summary ──────────────────────────────────────────────────────────


def print_summary(results, total_time):
    print()
    header = f'  {"test":<18} {"status":<14} {"duration":<8}  log'
    sep = f'  {"─" * 52}'

    print(f'{Col.CYAN}{"=" * 50}{Col.NC}')
    print(f'{Col.CYAN}  FrostVistaOS Test Results{Col.NC}')
    print(f'{Col.CYAN}{"=" * 50}{Col.NC}')
    print(header)
    print(sep)

    counts = {}
    colour = {
        'PASS': Col.GREEN,
        'PASS_EXPECTED_LOG': Col.CYAN,
        'EXPECTED_FAIL': Col.CYAN,
        'PASS_WARN': Col.YELLOW,
        'PASS_ERROR': Col.RED,
        'FAIL': Col.RED,
        'TIMEOUT': Col.YELLOW,
        'BUILD_FAIL': Col.RED,
        'LAUNCH_FAIL': Col.RED,
        'UNCERTAIN': Col.YELLOW,
        'UNCERTAIN_WARN': Col.YELLOW,
    }

    for test, status, dur, log_path in results:
        counts[status] = counts.get(status, 0) + 1
        sc = colour.get(status, Col.YELLOW)
        log_tag = f' {log_path.name}' if log_path else ''
        print(f'  {test:<18} {sc}{status:<14}{Col.NC} {dur:<6.1f}s{log_tag}')

    print(sep)

    passes = counts.get('PASS', 0)
    pass_expected_logs = counts.get('PASS_EXPECTED_LOG', 0)
    expected_fails = counts.get('EXPECTED_FAIL', 0)
    pass_warns = counts.get('PASS_WARN', 0)
    pass_errors = counts.get('PASS_ERROR', 0)
    fails = counts.get('FAIL', 0)
    timeouts = counts.get('TIMEOUT', 0)
    builds = counts.get('BUILD_FAIL', 0)
    launches = counts.get('LAUNCH_FAIL', 0)
    uncerts = counts.get('UNCERTAIN', 0)
    uncert_warns = counts.get('UNCERTAIN_WARN', 0)

    parts = [f'{Col.GREEN}{passes} PASS{Col.NC}']
    if pass_expected_logs:
        parts.append(f'{Col.CYAN}{pass_expected_logs} PASS_EXPECTED_LOG{Col.NC}')
    if expected_fails:
        parts.append(f'{Col.CYAN}{expected_fails} EXPECTED_FAIL{Col.NC}')
    if pass_warns:
        parts.append(f'{Col.YELLOW}{pass_warns} PASS_WARN{Col.NC}')
    if pass_errors:
        parts.append(f'{Col.RED}{pass_errors} PASS_ERROR{Col.NC}')
    if fails:
        parts.append(f'{Col.RED}{fails} FAIL{Col.NC}')
    if timeouts:
        parts.append(f'{Col.YELLOW}{timeouts} TIMEOUT{Col.NC}')
    if launches:
        parts.append(f'{Col.RED}{launches} LAUNCH_FAIL{Col.NC}')
    if builds:
        parts.append(f'{Col.RED}{builds} BUILD_FAIL{Col.NC}')
    if uncerts:
        parts.append(f'{Col.YELLOW}{uncerts} UNCERTAIN{Col.NC}')
    if uncert_warns:
        parts.append(f'{Col.YELLOW}{uncert_warns} UNCERTAIN_WARN{Col.NC}')

    print(f'  {", ".join(parts)}')
    print(f'  Total time: {total_time:.1f}s')
    print(f'{Col.CYAN}{"=" * 50}{Col.NC}')


# ── entry point ──────────────────────────────────────────────────────


def default_rootfs(test=None, arch='riscv'):
    """Honor test requirements before defaulting to EasyFS on both architectures."""
    if test in EXT4_TESTS:
        return 'ext4'
    return 'easyfs'


def parse_args(argv=None):
    p = argparse.ArgumentParser(description='Run FrostVistaOS tests in QEMU.')
    p.add_argument('-a', '--arch', choices=ARCHES, default='riscv',
                   help='Target architecture (default: riscv)')
    p.add_argument('-t', '--test', help='Run only this test')
    p.add_argument('-b', '--boot', choices=['bare', 'opensbi'],
                   help='Boot mode (default: bare for loongarch, opensbi otherwise)')
    p.add_argument('-T', '--timeout', type=int, default=15,
                   help='QEMU timeout per test in seconds (default: 15)')
    p.add_argument('-v', '--verbose', action='store_true',
                   help='Print QEMU output live (forces sequential, no capture)')
    p.add_argument('-o', '--log-dir', default='logs',
                   help='Log output directory (default: logs/)')
    p.add_argument('--list', action='store_true',
                   help='List available tests and exit')
    p.add_argument('--check', metavar='DIR',
                   help='Re-parse log files from DIR instead of running QEMU')
    p.add_argument('--skip-kernel', action='store_true',
                   help='Skip the initial kernel build')
    p.add_argument('--rootfs', choices=['ext4', 'easyfs', 'tmpfs'],
                   help='Root filesystem (default: easyfs on both architectures; test requirements take priority)')
    p.add_argument('--fs-list',
                   help='Filesystem list passed to make (default follows --rootfs)')
    p.add_argument('--log-level', default='INFO',
                   choices=['TRACE', 'DEBUG', 'INFO', 'WARN', 'ERROR'],
                   help='Kernel log level passed to make LOG=... (default: INFO)')
    return p.parse_args(argv)


def main():
    args = parse_args()

    global PROJ_ROOT
    PROJ_ROOT = Path(__file__).resolve().parent.parent
    arch = args.arch
    supported_tests = AUTOMATED_TESTS - ARCH_TEST_EXCLUSIONS.get(arch, frozenset())

    if arch == 'loongarch' and args.boot == 'opensbi':
        print(f'{Col.RED}Error: LoongArch currently supports bare boot only.{Col.NC}')
        return 1

    if args.list:
        print(f'Available tests for {arch}:')
        groups = (
            ('common', COMMON_TESTS),
            ('easyfs', EASYFS_TESTS),
            ('ext4', EXT4_TESTS),
        )
        for title, tests in groups:
            tests = [name for name in tests if name in supported_tests]
            if not tests:
                continue
            print(f'  {title}:')
            for name in tests:
                print(f'    {name}')
        known = set(ALL_TESTS) | MANUAL_TESTS | {'runner'}
        unclassified = []
        for f in sorted((PROJ_ROOT / 'test' / 'standalone').glob('test_*.c')):
            name = f.stem[len("test_"):]
            if name not in known:
                unclassified.append(name)
        if unclassified:
            print('  unclassified:')
            for name in unclassified:
                print(f'    {name}')
        return 0

    if args.check:
        log_dir = Path(args.check)
        if not log_dir.is_dir():
            print(f'{Col.RED}Error: {args.check} is not a directory{Col.NC}')
            return 1
        results = []
        for f in sorted(log_dir.glob('*.log')):
            text = f.read_text(errors='replace')
            name = log_test_name(f)
            check_rootfs = args.rootfs or default_rootfs(name, log_arch(f) or args.arch)
            results.append((name, classify(text, name, check_rootfs,
                                           log_arch(f) or args.arch),
                            0.0, f))
        print_summary(results, 0.0)
        return 0 if all(s in SUCCESS_STATUSES for _, s, _, _ in results) else 1

    rootfs = args.rootfs or default_rootfs(args.test, arch)
    test_list = ([args.test] if args.test
                 else [test for test in TESTS_BY_ROOTFS[rootfs]
                       if test in supported_tests])

    manual = [test for test in test_list if test in MANUAL_TESTS]
    if manual:
        print(f'{Col.RED}Error: {manual[0]} is a manual/demo test.{Col.NC}')
        print('Use fvsh_script for automated shell regression, or run the manual test with make qemu.')
        return 1

    unknown = [test for test in test_list if test not in AUTOMATED_TESTS]
    if unknown:
        print(f'{Col.RED}Error: unknown automated tests: '
              f'{", ".join(unknown)}{Col.NC}')
        return 1

    unsupported = [test for test in test_list if test not in supported_tests]
    if unsupported:
        print(f'{Col.RED}Error: tests not supported on {arch}: '
              f'{", ".join(unsupported)}{Col.NC}')
        return 1

    boot = args.boot or ('bare' if arch == 'loongarch' else 'opensbi')
    fs_list = args.fs_list or ' '.join(
        dict.fromkeys((rootfs, 'tmpfs', 'devtmpfs', 'procfs')))
    vflag = args.verbose
    log_level = args.log_level

    log_dir = Path(args.log_dir)
    log_dir.mkdir(parents=True, exist_ok=True)

    print(f'{Col.CYAN}FrostVistaOS Test Runner{Col.NC}')
    print(f'  Tests: {len(test_list)}   Arch: {arch}   Boot: {boot}   RootFS: {rootfs}   Log: {log_level}   Timeout: {args.timeout}s')
    print(f'  FS_LIST: {fs_list}')
    print()

    # clean up old QEMU
    kill_stale_qemu(arch)

    if not args.skip_kernel:
        if not build_kernel(arch, boot, fs_list, rootfs, log_level):
            return 1
        print()

    results = []
    start_total = time.time()
    interrupted = False

    try:
        for idx, test in enumerate(test_list, 1):
            print(f'  [{idx}/{len(test_list)}] {test:<18} ', end='', flush=True)

            status, dur, _ = run_one_test(
                arch, test, boot, fs_list, rootfs, log_level, args.timeout,
                vflag, log_dir,
            )

            c = {'PASS': Col.GREEN, 'PASS_EXPECTED_LOG': Col.CYAN,
                 'EXPECTED_FAIL': Col.CYAN,
                 'PASS_WARN': Col.YELLOW, 'PASS_ERROR': Col.RED, 'FAIL': Col.RED,
                 'TIMEOUT': Col.YELLOW, 'BUILD_FAIL': Col.RED,
                 'LAUNCH_FAIL': Col.RED, 'UNCERTAIN': Col.YELLOW,
                 'UNCERTAIN_WARN': Col.YELLOW}.get(status, Col.YELLOW)
            print(f'{c}{status}{Col.NC}  ({dur:.1f}s)')
            results.append((test, status, dur, None))

    except KeyboardInterrupt:
        interrupted = True
        print(f'\n{Col.YELLOW}Interrupted.{Col.NC}')

    total_time = time.time() - start_total
    print_summary(results, total_time)

    if interrupted:
        return 130
    return 0 if all(s in SUCCESS_STATUSES for _, s, _, _ in results) else 1



if __name__ == '__main__':
    sys.exit(main())
