#!/usr/bin/env python3

from os import getenv, environ
from pathlib import Path
from subprocess import run, PIPE, DEVNULL
from sys import argv
from tempfile import TemporaryDirectory
import json
import re

if len(argv) != 2:
    print("JSON info files script requires output file as argument")
    exit(1)

output_path = Path(argv[1])
output_dir = output_path.parent

assert getenv("WORK_DIR"), "$WORK_DIR required"

work_dir = Path(getenv("WORK_DIR"))

output = {}
previous = output_path.read_text() if output_path.is_file() else ""
build_keys = ("target", "version_number", "version_code")


def add_artifact(artifact, basename):
    pattern = re.compile(basename + r"\.Linux-([^.]+)\.tar\.[^.]+")
    for file in sorted(output_dir.glob("*.Linux-*.tar.*")):
        arch = pattern.fullmatch(file.name)
        if arch and file.is_file():
            output.setdefault(artifact, {})[arch.group(1)] = file.name


for json_file in sorted(work_dir.glob("*.json")):
    image_info = json.loads(json_file.read_text())

    # A shared work directory may contain only files from a previous build.
    # For direct invocations without make, use the first input as the reference.
    for key in build_keys:
        expected = output.get(key, getenv("PROFILE_" + key.upper()))
        if expected is not None and image_info[key] != expected:
            raise SystemExit(
                f"{json_file}: inconsistent {key}: expected {expected!r}, got {image_info[key]!r}"
            )

    if not output:
        # Reuse only profiles, never the old build timestamp or artifact list.
        old = json.loads(previous) if previous else {}
        output = image_info.copy()
        reuse = all(old.get(key) == image_info[key] for key in build_keys)
        output["profiles"] = old["profiles"] if reuse else {}

    # Refresh device metadata while retaining images built separately.
    device_id, profile = next(iter(image_info["profiles"].items()))
    cached = output["profiles"].get(device_id)
    if cached and cached["image_prefix"] == profile["image_prefix"]:
        profile["images"] = cached["images"] + profile["images"]
    output["profiles"][device_id] = profile

# make image lists unique by name, keep last/latest
for device_id, profile in output.get("profiles", {}).items():
    profile["images"] = list({e["name"]: e for e in profile["images"]}.values())


if output:
    (
        default_packages,
        output["arch_packages"],
        linux_version,
        linux_release,
        linux_vermagic,
    ) = run(
        [
            "make",
            "--no-print-directory",
            "-C",
            "target/linux/",
            "val.DEFAULT_PACKAGES",
            "val.ARCH_PACKAGES",
            "val.LINUX_VERSION",
            "val.LINUX_RELEASE",
            "val.LINUX_VERMAGIC",
            "V=s",
        ],
        stdout=PIPE,
        check=True,
        env=dict(environ, TOPDIR=str(Path.cwd())),
        universal_newlines=True,
    ).stdout.splitlines()

    output["default_packages"] = sorted(default_packages.split())
    output["linux_kernel"] = {
        "version": linux_version,
        "release": linux_release,
        "vermagic": linux_vermagic,
    }

    git_commit = run(
        ["git", "rev-parse", "HEAD"],
        stdout=PIPE,
        stderr=DEVNULL,
        universal_newlines=True,
    )
    if git_commit.returncode == 0:
        output["git_commit"] = git_commit.stdout.strip()

    dist = getenv("VERSION_DIST_SANITIZED", "openwrt")
    version = output["version_number"] + "-" if getenv("VERSION_FILENAMES") else ""
    target = output["target"].rstrip("/").replace("/", "-")
    for artifact in "imagebuilder", "sdk", "toolchain":
        prefix = re.escape(f"{dist}-{artifact}-{version}{target}")
        # SDK and toolchain archives may include compiler and libc suffixes.
        add_artifact(artifact, prefix + r"(?:_.*)?")
    add_artifact("llvm-bpf", r"llvm-bpf-.+")

    content = json.dumps(output, sort_keys=True, separators=(",", ":"))
    if content != previous:
        # A failed write must leave earlier batches available for the next run.
        with TemporaryDirectory(dir=output_dir, prefix=".profiles-") as tmpdir:
            pending = Path(tmpdir) / output_path.name
            pending.write_text(content)
            pending.replace(output_path)
else:
    print("JSON info file script could not find any JSON files for target")
