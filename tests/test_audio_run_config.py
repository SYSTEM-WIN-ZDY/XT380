# SPDX-License-Identifier: Apache-2.0
"""Check the actual default QEMU command without starting a VM or building."""
import os
from pathlib import Path
import shlex
import sys
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from tools import ninja_build


class AudioRunConfigTests(unittest.TestCase):
    def test_sudo_selection_respects_kvm_access_and_explicit_overrides(self):
        for environment, access, expected in (({}, True, False), ({}, False, True),
                                              ({"KVM": "0"}, False, False),
                                              ({"SUDO": "1"}, True, True),
                                              ({"SUDO": "0"}, False, False)):
            with self.subTest(environment=environment, access=access), \
                 patch.dict(os.environ, environment, clear=True), \
                 patch.object(ninja_build.os, "access", return_value=access):
                self.assertEqual(ninja_build.qemu_use_sudo(), expected)

    def test_wayland_gtk_selects_x11_unless_explicit(self):
        for override, expected in ((None, "x11"), ("wayland", "wayland")):
            environment = {"WAYLAND_DISPLAY": "wayland-1", "DISPLAY": ":0"}
            if override is not None:
                environment["GDK_BACKEND"] = override
            with self.subTest(override=override), patch.dict(os.environ, environment, clear=True), \
                 patch.object(ninja_build, "qemu_cmd", return_value="qemu-system-x86_64"), \
                 patch.object(ninja_build, "run"), patch.object(ninja_build.Path, "unlink"):
                ninja_build.run_qemu()
                self.assertEqual(os.environ["GDK_BACKEND"], expected)

    def command(self, **overrides):
        with patch.dict(os.environ, overrides, clear=True), \
             patch.object(ninja_build.os, "access", return_value=False), \
             patch.object(ninja_build, "auto_qemu_audio", return_value=(ninja_build.SDL_AUDIO_BACKEND, {})), \
             patch.object(ninja_build, "qemu_hda_codec", side_effect=lambda: overrides.get("HDA_CODEC", "hda-output")):
            return shlex.split(ninja_build.qemu_cmd())

    def value(self, arguments, option):
        return arguments[arguments.index(option) + 1]

    def test_defaults_use_sudo_and_unpaused_qemu(self):
        arguments = self.command()
        self.assertEqual(arguments[:3], ["sudo", "-E", "env"])
        self.assertEqual(self.value(arguments, "--display"), "gtk")
        self.assertEqual(self.value(arguments, "-m"), "8192")
        self.assertEqual(self.value(arguments, "-smp"), "4")
        self.assertIn("--enable-kvm", arguments)
        self.assertEqual(self.value(arguments, "-cpu"), "host")
        self.assertNotIn("-s", arguments)
        self.assertNotIn("-S", arguments)
        self.assertEqual(self.value(arguments, "-audiodev"), "sdl,out.buffer-count=8,id=snd0")
        self.assertIn("ich9-intel-hda", arguments)
        self.assertIn("hda-output,audiodev=snd0", arguments)

    def test_explicit_audio_codec_display_and_cpu_count_overrides(self):
        arguments = self.command(AUDIO_BACKEND="pa", HDA_CODEC="hda-duplex,use-timer=on",
                                 DISPLAY_BACKEND="sdl", SMP="2")
        self.assertEqual(self.value(arguments, "-audiodev"), "pa,id=snd0")
        self.assertIn("hda-duplex,use-timer=on,audiodev=snd0", arguments)
        self.assertNotIn("hda-output,audiodev=snd0", arguments)
        self.assertEqual(self.value(arguments, "--display"), "sdl")
        self.assertEqual(self.value(arguments, "-smp"), "2")
        self.assertEqual(self.value(arguments, "-m"), "8192")
        self.assertEqual(arguments[0], "sudo")
        self.assertIn("--enable-kvm", arguments)
        self.assertNotIn("-S", arguments)

    def test_legacy_output_models(self):
        for choice, model in (("sb16", "sb16"), ("ac97", "AC97")):
            arguments = self.command(AUDIO_DEVICE=choice)
            self.assertIn(model + ",audiodev=snd0", arguments)
            self.assertNotIn("ich9-intel-hda", arguments)
        with self.assertRaises(ValueError):
            self.command(AUDIO_DEVICE="unsupported")

    def test_explicit_sdl_queue_override_is_passed_through(self):
        arguments = self.command(AUDIO_BACKEND="sdl,out.buffer-count=4")
        self.assertEqual(self.value(arguments, "-audiodev"), "sdl,out.buffer-count=4,id=snd0")
        self.assertIn("hda-output,audiodev=snd0", arguments)

    def test_explicit_debug_sudo_and_kvm_disabling_remains_supported(self):
        arguments = self.command(DEBUG="0", SUDO="0", KVM="0")
        self.assertEqual(arguments[0], "qemu-system-x86_64")
        self.assertNotIn("sudo", arguments)
        self.assertNotIn("--enable-kvm", arguments)
        self.assertEqual(self.value(arguments, "-cpu"), "max")
        self.assertNotIn("-s", arguments)
        self.assertNotIn("-S", arguments)
        self.assertEqual(self.value(arguments, "-audiodev"), "sdl,out.buffer-count=8,id=snd0")
        self.assertIn("hda-output,audiodev=snd0", arguments)


if __name__ == "__main__":
    unittest.main()
