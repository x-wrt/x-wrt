#!/usr/bin/env python3
"""Run with python3 scripts/tests/json-overview-image-info.py."""

import json
import os
from pathlib import Path
import resource
import subprocess
import sys
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / "json_overview_image_info.py"


class ImageOverviewTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.work = self.root / "json_info_files"
        self.work.mkdir()
        self.output = self.root / "bin/profiles.json"
        self.output.parent.mkdir()
        linux = self.root / "target/linux"
        linux.mkdir(parents=True)
        (linux / "Makefile").write_text(
            "ifneq ($(TOPDIR),$(abspath ../..))\n$(error incorrect TOPDIR)\nendif\n"
            "val.%:\n\t@echo '$*'\n"
        )

    def image(self, device, name, epoch=1, **overrides):
        info = dict(target="mediatek/filogic", version_number="26.10_b1",
                    version_code="shared", source_date_epoch=epoch,
                    profiles={device: {
                        "image_prefix": device,
                        "device_packages": [f"pkg-{epoch}"],
                        "images": [{"name": name, "size": epoch}],
                    }})
        info.update(overrides)
        (self.work / (name + ".json")).write_text(json.dumps(info))

    def generate(self, preexec_fn=None, **settings):
        env = dict(os.environ, WORK_DIR=str(self.work),
                   VERSION_DIST_SANITIZED="x-wrt", VERSION_FILENAMES="y")
        for key in ("PROFILE_TARGET", "PROFILE_VERSION_NUMBER", "PROFILE_VERSION_CODE"):
            env.pop(key, None)
        env.update(settings)
        for key in ("TOPDIR", "MAKEFLAGS", "MAKEOVERRIDES", "GIT_DIR", "GIT_WORK_TREE"):
            env.pop(key, None)
        subprocess.run([sys.executable, SCRIPT, self.output], cwd=self.root, env=env,
                       check=True, capture_output=True, text=True, preexec_fn=preexec_fn)
        return json.loads(self.output.read_text())

    def test_incremental_build(self):
        self.image("first", "factory")
        self.image("first", "sysupgrade")
        self.image("other", "other-image")
        self.generate()
        for file in self.work.glob("*.json"):
            file.unlink()
        self.image("first", "factory", epoch=2)
        result = self.generate()
        self.assertEqual(result["source_date_epoch"], 2)
        self.assertIn("other", result["profiles"])
        device = result["profiles"]["first"]
        self.assertEqual(device["device_packages"], ["pkg-2"])
        self.assertEqual(device["images"], [{"name": "factory", "size": 2},
                                             {"name": "sysupgrade", "size": 1}])
        os.utime(self.output, (1, 1))
        self.generate()
        self.assertEqual(self.output.stat().st_mtime, 1)

    def test_failed_write_preserves_previous_batch(self):
        self.image("first", "factory")
        self.generate()
        before = self.output.read_bytes()
        (self.work / "factory.json").unlink()
        self.image("second", "sysupgrade")

        def limit_output():
            resource.setrlimit(resource.RLIMIT_FSIZE, (len(before), len(before)))

        with self.assertRaises(subprocess.CalledProcessError):
            self.generate(preexec_fn=limit_output)
        self.assertEqual(self.output.read_bytes(), before)
        self.assertEqual(list(self.generate()["profiles"]), ["first", "second"])

    def test_build_identity(self):
        for key in ("target", "version_number", "version_code"):
            with self.subTest(key=key):
                self.image("old", "old")
                self.generate()
                before = self.output.read_bytes()
                self.image("new", "new", **{key: "changed"})
                with self.assertRaises(subprocess.CalledProcessError) as error:
                    self.generate()
                self.assertIn("inconsistent", error.exception.stderr)
                self.assertEqual(self.output.read_bytes(), before)
                (self.work / "old.json").unlink()
                self.assertEqual(list(self.generate()["profiles"]), ["new"])
                (self.work / "new.json").unlink()

    def test_stale_work_directory(self):
        self.image("board", "image")
        settings = dict(PROFILE_TARGET="mediatek/filogic",
                        PROFILE_VERSION_NUMBER="26.10_b1", PROFILE_VERSION_CODE="shared")
        self.generate(**settings)
        before = self.output.read_bytes()
        for key in settings:
            with self.subTest(key=key):
                with self.assertRaises(subprocess.CalledProcessError) as error:
                    self.generate(**{**settings, key: "different"})
                self.assertIn("inconsistent", error.exception.stderr)
                self.assertEqual(self.output.read_bytes(), before)

    def test_artifact_names(self):
        self.image("first", "factory")
        sdk = "x-wrt-sdk-26.10_b1-mediatek-filogic_gcc-15.3.0_musl.Linux-x86_64.tar.zst"
        ib = "openwrt-imagebuilder-mediatek-filogic.Linux-aarch64.tar.zst"
        llvm = "llvm-bpf-20.Linux-x86_64.tar.zst"
        for name in (sdk, ib, llvm, sdk + ".sig", sdk.replace("b1", "b2"),
                     sdk.replace("filogic", "filogic2")):
            (self.output.parent / name).touch()
        result = self.generate()
        self.assertEqual(result["sdk"], {"x86_64": sdk})
        self.assertEqual(result["llvm-bpf"], {"x86_64": llvm})
        self.assertNotIn("imagebuilder", result)
        result = self.generate(VERSION_DIST_SANITIZED="openwrt", VERSION_FILENAMES="")
        self.assertEqual(result["imagebuilder"], {"aarch64": ib})
        self.assertNotIn("sdk", result)


if __name__ == "__main__":
    unittest.main()
