#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only

import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
TOOLS = {
    "dropbear-bin": ("usr/bin/dropbearkey", "usr/sbin/dropbear"),
    "iperf3": ("usr/bin/iperf3",),
    "ethtool": ("usr/sbin/ethtool",),
    "iproute2": ("usr/bin/ip", "usr/bin/ss"),
    "tcpdump": ("usr/bin/tcpdump",),
}
INTERPRETER = "ld-linux-armhf.so.3"


def output(*args):
    return subprocess.check_output(args, text=True)


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def unpack_packages(cache, unpacked):
    mirror = os.environ.get("DS414J_DEB_MIRROR", "https://deb.debian.org/debian")
    for line in (HERE / "packages.lock").read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        package, version, digest, relative = line.split()
        archive = cache / Path(relative).name
        if not archive.exists():
            if os.environ.get("DS414J_DEB_OFFLINE") == "1":
                raise ValueError(f"missing locked package: {archive}")
            with tempfile.NamedTemporaryFile(dir=cache) as download:
                subprocess.run(("curl", "-fsSL", "--retry", "2", "--max-time", "90",
                                "-o", download.name, f"{mirror.rstrip('/')}/{relative}"),
                               check=True)
                if sha256(Path(download.name)) != digest:
                    raise ValueError(f"{package} download SHA-256 mismatch")
                archive.write_bytes(Path(download.name).read_bytes())
        if sha256(archive) != digest:
            raise ValueError(f"{archive} SHA-256 mismatch")
        for field, expected in (("Package", package), ("Version", version),
                                ("Architecture", "armhf")):
            if output("dpkg-deb", "-f", archive, field).strip() != expected:
                raise ValueError(f"{archive}: unexpected {field}")
        subprocess.run(("dpkg-deb", "-x", archive, unpacked / package), check=True)


def collect_elfs(unpacked):
    files = {f"/{path}": unpacked / package / path
             for package, paths in TOOLS.items() for path in paths}
    queue = list(files.values())
    # glibc loads libgcc_s lazily when iperf3 cancels a worker thread.
    required = {INTERPRETER, "libgcc_s.so.1"}
    for elf in queue:
        metadata = output("readelf", "-hld", elf)
        if not re.search(r"Machine:\s+ARM\b", metadata) or "hard-float ABI" not in metadata:
            raise ValueError(f"{elf} is not an ARM hard-float ELF")
        loader = re.search(r"Requesting program interpreter: ([^\]]+)", metadata)
        if loader and loader[1] != f"/lib/{INTERPRETER}":
            raise ValueError(f"{elf}: unexpected interpreter {loader[1]}")
        required.update(re.findall(r"Shared library: \[([^\]]+)\]", metadata))
        for name in sorted(required):
            dest = f"/lib/{name}"
            if dest in files:
                continue
            matches = list(unpacked.glob(f"*/usr/lib/arm-linux-gnueabihf/{name}"))
            if len(matches) != 1 or not matches[0].is_file():
                raise ValueError(f"expected one ARM dependency {name}, got {matches}")
            files[dest] = matches[0]
            queue.append(matches[0])
    return files


def authorized_key(value):
    if not value:
        return ""
    key = Path(value)
    lines = key.read_text(encoding="ascii").strip().splitlines()
    if len(lines) != 1 or not re.fullmatch(
            r"(ssh-ed25519|ssh-rsa|ecdsa-sha2-nistp(?:256|384|521)) [A-Za-z0-9+/]+=*(?: [^\r\n]*)?",
            lines[0]):
        raise ValueError("DS414J_SSH_PUBKEY must name a single OpenSSH public key")
    subprocess.run(("ssh-keygen", "-l", "-f", key), check=True,
                   stdout=subprocess.DEVNULL)
    return " ".join(lines[0].split()[:2]) + "\n"


def write_manifest(cache, build):
    key = authorized_key(os.environ.get("DS414J_SSH_PUBKEY"))
    staged = build / "dev-initramfs"
    staged.mkdir(parents=True, exist_ok=True)
    cache.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=staged) as workspace:
        unpacked = Path(workspace)
        unpack_packages(cache, unpacked)
        files = collect_elfs(unpacked)
        manifest = [
            "dir /etc 755 0 0", "dir /root 700 0 0", "dir /root/.ssh 700 0 0",
            "dir /run 755 0 0", "dir /usr 755 0 0", "dir /usr/bin 755 0 0",
            "dir /usr/sbin 755 0 0",
        ]
        # /lib is already declared in the firmware part of the main manifest.
        for dest, elf in sorted(files.items()):
            target = staged / elf.name
            target.write_bytes(elf.read_bytes())
            manifest.append(f"file {dest} {target} 755 0 0")
    for name in ("lab-net", "start-ssh"):
        manifest.append(f"file /usr/sbin/{name} {HERE / name} 755 0 0")

    config = {
        "/etc/passwd": ("644", "root:x:0:0:root:/root:/bin/sh\n"
                        "tcpdump:x:107:107:tcpdump:/nonexistent:/bin/false\n"),
        "/etc/group": ("644", "root:x:0:\ntcpdump:x:107:\n"),
        "/etc/shadow": ("600", "root:*:0:0:99999:7:::\n"),
        "/etc/shells": ("644", "/bin/sh\n"),
        "/etc/nsswitch.conf": ("644", "passwd: files\ngroup: files\nshadow: files\nhosts: files\n"),
        "/root/.ssh/authorized_keys": ("600", key),
    }
    for dest, (mode, content) in config.items():
        target = staged / Path(dest).name
        target.write_text(content)
        manifest.append(f"file {dest} {target} {mode} 0 0")
    print("\n".join(manifest))


if __name__ == "__main__":
    try:
        write_manifest(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve())
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        sys.exit(f"DS414j initramfs: {error}")
