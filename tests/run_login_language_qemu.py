#!/usr/bin/env python3
"""Check seven real pre-login account languages in a disposable FAT32 guest."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile

from run_app_text_audit import ROOT, Guest, build_observed_app, run, stage

LANGUAGES = ("zh_CN", "en_US", "zh_MS", "zh_TW", "ja_JP", "fr", "de")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    args = parser.parse_args()
    evidence = args.artifact_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    original = hashlib.sha256(args.image.read_bytes()).hexdigest()
    catalogs = {}
    for language in LANGUAGES:
        catalogs[language] = {}
        for path in [ROOT / "translations" / (language + ".json"),
                     *sorted((ROOT / "translations" / language).glob("*.json"))]:
            catalogs[language].update(json.loads(path.read_text()))
    with tempfile.TemporaryDirectory(prefix="xj380-login-languages-") as temporary:
        work = Path(temporary)
        image = work / "system.img"
        run("cp", "--reflink=auto", "--sparse=always", args.image, image)
        app = build_observed_app("login", work, None)
        stage(image, work, app, "login", "zh_CN", ROOT / "out/kernel.krl", None,
              "original", "/users/audituser/desktop/Language audit")
        spec = str(image) + "@@1048576"
        def copy(source, destination):
            run("mcopy", "-o", "-i", spec, source, "::" + destination)
        for suffix in (".pending", ".commit"):
            subprocess.run(["mdel", "-i", spec, "::/system/config/usereg.dat" + suffix],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        def account(name):
            return struct.pack("<64si7?5xQQi64s4x", name.encode(), 2, *([True] * 7),
                               0, 0, 0, b"LocaleAudit123")
        registry = work / "registry.dat"
        registry.write_bytes(struct.pack("<i4x", 7) +
                             b"".join(account("locale" + str(i)) for i in range(7)) + bytes(168 * 121))
        copy(registry, "/system/config/usereg.dat")
        for number in range(7):
            username = "locale" + str(number)
            subprocess.run(["mmd", "-i", spec, "::/users/" + username], check=True,
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
            settings = work / (username + ".json")
            settings.write_text(json.dumps({"language": number, "private_setting": "not exposed"}))
            copy(settings, "/users/" + username + "/settings.json")
        # The first selected account must override this different installation
        # seed, rather than read the login process owner's preferences.
        seed = work / "language.dat"
        seed.write_text("de")
        copy(seed, "/system/config/language.dat")
        guest = Guest(image, work, evidence)
        guest.audit_image_spec = spec
        guest.audit_logfile = "::/apps/system/login/app-text-audit.log"
        captures = []
        try:
            guest.wait(lambda text: re.search(r"APP_TEXT_PRESENT (?:refresh|endpaint) [1-9]", text), timeout=300)
            rows = guest.capture("zh_CN")
            assert any(row["text"] == "locale0" for row in rows), rows
            assert any(row["text"] == catalogs["zh_CN"]["login.ui.sign_in"] for row in rows), rows
            captures.append("zh_CN")
            guest.calibrate_mouse(False)
            guest.type("ab")
            guest.capture("zh_CN-password")
            captures.append("zh_CN-password")
            for number in range(1, 8):
                language = LANGUAGES[number % 7]
                previous = max(row["sequence"] for row in guest.draws(guest.serial()))
                guest.click_and_present(300, 135, catalogs[language]["login.ui.sign_in"])
                guest.page_start_sequence = max(previous, guest.page_start_sequence)
                label = language if number < 7 else "back-to-zh_CN"
                rows = guest.capture(label)
                assert any(row["text"] == "locale" + str(number % 7) for row in rows), rows
                assert any(row["text"] == catalogs[language]["login.ui.password"] for row in rows), rows
                assert not any(row["text"] == "**" for row in rows), rows
                captures.append(label)
                if number < 7:
                    guest.type("ab")
                    rows = guest.capture(language + "-password")
                    assert any(row["text"] == "**" for row in rows), rows
                    captures.append(language + "-password")
        finally:
            guest.close()
    assert hashlib.sha256(args.image.read_bytes()).hexdigest() == original
    report = {"status": "PASS", "languages": list(LANGUAGES), "captures": captures,
              "source_image_unchanged": True, "installation_seed": "de"}
    (evidence / "verification.json").write_text(json.dumps(report, indent=2))
    print("PASS: seven selected-account languages and wraparound; installation seed differs", flush=True)


if __name__ == "__main__":
    main()
