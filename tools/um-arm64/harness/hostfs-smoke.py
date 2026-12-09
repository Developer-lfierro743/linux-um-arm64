#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Boot a single-core HostFS RC2 bionic artifact on Linux/arm64 without attaching a guest disk."""
import argparse
import os
from pathlib import Path
import platform
import re
import selectors
import signal
import socket
import struct
import subprocess
import tempfile
import time
from typing import NamedTuple, Optional

HARN = Path(__file__).resolve().parent
MARKER = b"UML_SMP_SMOKE_OK cpus="
MARKER_LINE = re.compile(rb"(?m)^" + MARKER + rb"(\d+)\r?\n")
HOSTFS_MARKER_LINE = re.compile(rb"(?m)^ASL_HOSTFS_SMOKE_OK\r?\n")
MCONSOLE_HALT = struct.pack("=III", 0xcafebabe, 2, 4) + b"halt"
MCONSOLE_HALT_OK = struct.pack("=III", 0, 0, 1) + b"\0"


class BootResult(NamedTuple):
    log: bytes
    status: Optional[int]
    error: Optional[str]


def build_initrd(work):
    cc = os.environ.get("CC") or "cc"
    subprocess.run([cc, "-Wall", "-Wextra", "-Werror", "-O2", "-static",
                    "-pthread", "-Wl,-z,max-page-size=16384", "-o", "init",
                    HARN / "probe/hostfssmoke.c"], check=True, cwd=work)
    subprocess.run([cc, "-O2", "-o", "gen_init_cpio",
                    HARN.parents[2] / "usr/gen_init_cpio.c"], check=True, cwd=work)
    (work / "files").write_text("dir /dev 0755 0 0\n"
                                "nod /dev/console 0600 0 0 c 5 1\n"
                                "file /init init 0755 0 0\n")
    with (work / "initrd.cpio").open("wb") as archive:
        subprocess.run(["./gen_init_cpio", "files"], stdout=archive,
                       check=True, cwd=work)
    return work / "initrd.cpio"


def signal_group(pid, sig):
    try:
        os.killpg(pid, sig)
    except ProcessLookupError:
        pass


def boot(kernel, stub, initrd, work, ncpus, mode, *, timeout: float = 30) -> BootResult:
    work = work.resolve()
    work.mkdir(mode=0o700)
    command = [kernel, f"stub_exe={stub}", f"initrd={initrd}", "rdinit=/init",
               "mem=128M", "panic=-1", "con=null", "con0=null,fd:1", "umid=smoke",
               f"ncpus={ncpus}", *mode]
    env = dict(os.environ, HOME=str(work), TMPDIR=str(work), TMP=str(work), TEMP=str(work))
    log = bytearray()
    error = None
    halt_sent = False
    with selectors.DefaultSelector() as ready, \
            socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as mconsole:
        child = subprocess.Popen(command, cwd=work, env=env, start_new_session=True,
                                 stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                 stderr=subprocess.STDOUT)
        assert child.stdout is not None  # stdout=PIPE above
        with child.stdout:
            try:
                fd = child.stdout.fileno()
                ready.register(fd, selectors.EVENT_READ)
                deadline = time.monotonic() + timeout
                while (remaining := deadline - time.monotonic()) > 0 and ready.select(remaining):
                    chunk = os.read(fd, 65536)
                    if not chunk:
                        child.wait(timeout=max(0, deadline - time.monotonic()))
                        break
                    log.extend(chunk)
                    if (not halt_sent and error is None
                            and MARKER_LINE.search(log)
                            and HOSTFS_MARKER_LINE.search(log)):
                        try:
                            # This socket belongs to this boot's private HOME only.
                            mconsole.setblocking(False)
                            mconsole.bind(str(work / "mconsole-client"))
                            mconsole.connect(str(work / ".uml/smoke/mconsole"))
                            mconsole.send(MCONSOLE_HALT)
                            halt_sent = True
                        except OSError as exc:
                            error = f"mconsole halt request failed: {exc}"
                else:
                    error = error or "timed out draining the UML console"

                # UML replies before halting. Don't block console reads on the reply.
                if halt_sent and child.returncode is not None:
                    try:
                        if mconsole.recv(1024) != MCONSOLE_HALT_OK:
                            error = "unexpected mconsole halt reply"
                    except OSError as exc:
                        error = f"missing mconsole halt reply: {exc}"
            except subprocess.TimeoutExpired:
                error = error or "timed out waiting for UML to exit"
            finally:
                # Only signal the new group, and never after reaping its leader.
                if child.returncode is None:
                    for sig in (signal.SIGTERM, signal.SIGKILL):
                        signal_group(child.pid, sig)
                        try:
                            child.wait(timeout=3)
                            break
                        except subprocess.TimeoutExpired:
                            pass
                    else:
                        error = "UML did not exit after SIGKILL"
    return BootResult(bytes(log), child.returncode, error)


def passed(result: BootResult, cpus: int) -> bool:
    lines = result.log.splitlines()
    return (result.status == 0 and result.error is None
            and b"Userspace mode: SECCOMP" in lines
            and b"ASL_HOSTFS_SMOKE_OK" in lines 
            and any(m[1] == str(cpus).encode() for m in MARKER_LINE.finditer(result.log))
            and not re.search(rb"Kernel panic|\bBUG:|\bWARNING:", result.log))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("artifacts", type=Path, help="contains linux-bionic and stub_exe_bionic")
    parser.add_argument("--logs", required=True, type=Path)
    args = parser.parse_args()
    if platform.machine() != "aarch64":
        parser.error("requires an arm64 host, not qemu-user")
    if len(os.sched_getaffinity(0)) < 1:
        parser.error("the host does not have enough CPUs for this test")
    kernel = (args.artifacts / "linux-bionic").resolve()
    stub = (args.artifacts / "stub_exe_bionic").resolve()
    for binary in (kernel, stub):
        if not binary.is_file() or not os.access(binary, os.X_OK):
            parser.error(f"not an executable file: {binary}")

    cases = [("single-cpu", 1, ["seccomp=on"])]
    args.logs.mkdir(parents=True, exist_ok=True)
    failed = False
    with tempfile.TemporaryDirectory(prefix="uml-hostfs-") as scratch:
        work = Path(scratch)
        initrd = build_initrd(work)
        export = work / "export"
        export.mkdir(mode=0o700)
        sample = export / "test.txt"
        expected = b"ASL HostFS CI test\n"
        sample.write_bytes(expected)
        for name, cpus, mode in cases:
            result = boot(kernel, stub, initrd, work / name, cpus,
                          [*mode, f"hostfs={export}"])
            logfile = args.logs / f"{name}.log"
            logfile.write_bytes(result.log)
            ok = (passed(result, cpus)
                  and sample.is_file()
                  and sample.read_bytes() == expected
                  and set(export.iterdir()) == {sample})
            print(f"{name}: {'PASS' if ok else 'FAIL'} (SECCOMP, {cpus} CPUs expected)")
            if not ok:
                failed = True
                print(f"  UML exit status: {result.status}")
                if result.error is not None:
                    print(f"  {result.error}")
                for line in result.log.splitlines():
                    if line.startswith((b"Userspace mode:", b"smp: Brought up", MARKER)):
                        print("  " + line.decode(errors="replace"))
                print(f"  full log: {logfile}")
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
