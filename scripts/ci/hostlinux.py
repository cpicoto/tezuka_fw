"""Run Linux tools from the bench scripts: directly on Linux, through WSL on Windows."""
import hashlib
import os
import shlex
import subprocess

WIN = os.name == "nt"


def wsl_path(p):
    """Local path -> the path Linux tools see (/mnt/<drive>/... under WSL)."""
    p = os.path.abspath(p)
    if not WIN:
        return p
    drive, rest = os.path.splitdrive(p)
    if not drive or drive.startswith("\\\\"):
        raise ValueError(f"no WSL path for {p}")
    return f"/mnt/{drive[0].lower()}{rest.replace(os.sep, '/')}"


def linux(cmd, check=True, capture=False, timeout=600):
    """Run a Linux command line (list of args) here or in WSL."""
    full = ["wsl", "-e", "bash", "-lc", " ".join(shlex.quote(str(c)) for c in cmd)] if WIN else [str(c) for c in cmd]
    return subprocess.run(full, check=check, capture_output=capture, text=capture, timeout=timeout)


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for blk in iter(lambda: f.read(1 << 20), b""):
            h.update(blk)
    return h.hexdigest()
