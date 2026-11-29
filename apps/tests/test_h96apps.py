#!/usr/bin/env python3
"""Host tests for apps/h96apps.py. No network, no adb: APKs are synthesised here byte by byte.

    python3 -m unittest discover -s apps/tests -v
"""
import contextlib
import copy
import hashlib
import io
import json
import os
import shutil
import struct
import sys
import tempfile
import unittest
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import h96apps as h  # noqa: E402

ANDROID_NS = "http://schemas.android.com/apk/res/android"
NONE = 0xFFFFFFFF


# ───────────────────────── binary AndroidManifest.xml ─────────────────────────

def _chunk(ctype, header_rest, body, header_size=None):
    hsize = header_size or 8 + len(header_rest)
    return struct.pack("<HHI", ctype, hsize, hsize + len(body)) + header_rest + body


def _string_pool(strings, utf8):
    data, offsets = b"", []
    for s in strings:
        offsets.append(len(data))
        if utf8:
            b = s.encode("utf-8")
            assert len(b) < 128 and len(s) < 128
            data += bytes([len(s), len(b)]) + b + b"\0"
        else:
            data += struct.pack("<H", len(s)) + s.encode("utf-16-le") + b"\0\0"
    data += b"\0" * (-len(data) % 4)
    strings_start = 28 + 4 * len(strings)
    header = struct.pack("<IIIII", len(strings), 0, 0x100 if utf8 else 0, strings_start, 0)
    body = struct.pack(f"<{len(strings)}I", *offsets) + data
    return _chunk(0x0001, header, body, header_size=28)


def _element(name, attrs):
    """attrs: (ns, name, raw, dtype, data) tuples, indices into the string pool."""
    ext = struct.pack("<IIHHHHHH", NONE, name, 20, 20, len(attrs), 0, 0, 0)
    body = ext + b"".join(struct.pack("<IIIHBBI", ns, n, raw, 8, 0, t, d) for ns, n, raw, t, d in attrs)
    return _chunk(0x0102, struct.pack("<II", 1, NONE), body, header_size=16)


def _end(name):
    return _chunk(0x0103, struct.pack("<II", 1, NONE), struct.pack("<II", NONE, name), header_size=16)


def axml(package, version_code, version_name, min_sdk=21, target_sdk=34, utf8=False):
    # attribute names that carry resource ids come first, as aapt2 lays them out
    strings = ["versionCode", "versionName", "minSdkVersion", "targetSdkVersion",
               "android", ANDROID_NS, "package", "manifest", "uses-sdk", package, version_name]
    ix = {s: i for i, s in enumerate(strings)}
    resmap = _chunk(0x0180, b"", struct.pack("<4I", 0x0101021B, 0x0101021C, 0x0101020C, 0x01010270))
    ns = ix[ANDROID_NS]
    manifest = _element(ix["manifest"], [
        (ns, ix["versionCode"], NONE, 0x10, version_code),
        (ns, ix["versionName"], ix[version_name], 0x03, ix[version_name]),
        (NONE, ix["package"], ix[package], 0x03, ix[package]),
    ])
    uses_sdk = _element(ix["uses-sdk"], [
        (ns, ix["minSdkVersion"], NONE, 0x10, min_sdk),
        (ns, ix["targetSdkVersion"], NONE, 0x10, target_sdk),
    ])
    body = (_string_pool(strings, utf8) + resmap + manifest + uses_sdk + _end(ix["uses-sdk"])
            + _end(ix["manifest"]))
    return _chunk(0x0003, b"", body)


# ───────────────────────── certificates and signing blocks ─────────────────────────

def der(tag, content):
    n = len(content)
    if n < 128:
        ln = bytes([n])
    else:
        b = n.to_bytes((n.bit_length() + 7) // 8, "big")
        ln = bytes([0x80 | len(b)]) + b
    return bytes([tag]) + ln + content


def fake_cert(label):
    # not a real X.509 certificate: the tool only hashes the DER element as stored
    return der(0x30, der(0x02, b"\x01") + der(0x0C, label.encode() + b"-" + b"x" * 150))


def pkcs7(cert):
    signed_data = der(0x30, der(0x02, b"\x01") + der(0x31, b"") + der(0x30, der(0x06, b"\x2a\x86\x48"))
                      + der(0xA0, cert) + der(0x31, b""))
    return der(0x30, der(0x06, b"\x2a\x86\x48\x86\xf7\x0d\x01\x07\x02") + der(0xA0, signed_data))


def lp(b):
    return struct.pack("<I", len(b)) + b


def scheme_value(cert, v3=False):
    if v3:
        signed = lp(b"") + lp(lp(cert)) + struct.pack("<II", 28, 0x7FFFFFFF) + lp(b"")
        signer = lp(signed) + struct.pack("<II", 28, 0x7FFFFFFF) + lp(b"") + lp(b"pubkey")
    else:
        signed = lp(b"") + lp(lp(cert)) + lp(b"")
        signer = lp(signed) + lp(b"") + lp(b"pubkey")
    return lp(lp(signer))


def signing_block(pairs):
    body = b"".join(struct.pack("<QI", 4 + len(v), pid) + v for pid, v in pairs)
    size = len(body) + 8 + 16
    return struct.pack("<Q", size) + body + struct.pack("<Q", size) + h.APK_SIG_BLOCK_MAGIC


def make_apk(path, manifest, abis=("arm64-v8a",), v1=None, pairs=()):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as z:
        z.writestr("AndroidManifest.xml", manifest)
        z.writestr("classes.dex", b"dex\n035\0")
        for abi in abis:
            z.writestr(f"lib/{abi}/libnative.so", b"\x7fELF")
        if v1 is not None:
            z.writestr("META-INF/CERT.RSA", pkcs7(v1))
    data = buf.getvalue()
    if pairs:
        eocd = data.rfind(b"PK\x05\x06")
        cd = struct.unpack_from("<I", data, eocd + 16)[0]
        block = signing_block(pairs)
        data = bytearray(data[:cd] + block + data[cd:])
        eocd += len(block)
        struct.pack_into("<I", data, eocd + 16, cd + len(block))
        data = bytes(data)
    with open(path, "wb") as f:
        f.write(data)
    return path


def sha(b):
    return hashlib.sha256(b).hexdigest()


# ───────────────────────── tests ─────────────────────────

class TmpDir(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="h96apps-")
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def p(self, name):
        return os.path.join(self.tmp, name)


class TestManifest(unittest.TestCase):
    def test_utf16_pool(self):
        info = h.parse_axml(axml("org.example.beta", 2475, "32.85", 17, 34))
        self.assertEqual(info, {"versionCode": 2475, "versionName": "32.85", "package": "org.example.beta",
                                "minSdkVersion": 17, "targetSdkVersion": 34})

    def test_utf8_pool(self):
        info = h.parse_axml(axml("org.videolan.vlc", 13070106, "3.7.1", 17, 36, utf8=True))
        self.assertEqual((info["package"], info["versionCode"], info["versionName"], info["targetSdkVersion"]),
                         ("org.videolan.vlc", 13070106, "3.7.1", 36))

    def test_not_binary_xml(self):
        with self.assertRaises(h.VerifyFailed):
            h.parse_axml(b"<?xml version='1.0'?><manifest/>")


class TestSigners(TmpDir):
    def test_v3_wins_over_v2_and_v1(self):
        c1, c2, c3 = fake_cert("v1"), fake_cert("v2"), fake_cert("v3")
        apk = make_apk(self.p("a.apk"), axml("p.q", 1, "1"), v1=c1,
                       pairs=[(h.SIG_V2, scheme_value(c2)), (h.SIG_V3, scheme_value(c3, v3=True))])
        s = h.apk_signers(apk)
        self.assertEqual(s, {"v1": [sha(c1)], "v2": [sha(c2)], "v3": [sha(c3)]})
        self.assertEqual(h.effective_signer(s), sha(c3))

    def test_v2_only(self):
        c = fake_cert("only")
        apk = make_apk(self.p("b.apk"), axml("p.q", 1, "1"), pairs=[(h.SIG_V2, scheme_value(c))])
        self.assertEqual(h.effective_signer(h.apk_signers(apk)), sha(c))

    def test_v1_only(self):
        c = fake_cert("jar")
        apk = make_apk(self.p("c.apk"), axml("p.q", 1, "1"), v1=c)
        self.assertEqual(h.apk_signers(apk), {"v1": [sha(c)]})

    def test_unknown_block_ids_are_skipped(self):
        c = fake_cert("v2")
        apk = make_apk(self.p("d.apk"), axml("p.q", 1, "1"),
                       pairs=[(0x42726577, b"\0" * 64), (h.SIG_V2, scheme_value(c))])   # padding/verity ids
        self.assertEqual(h.effective_signer(h.apk_signers(apk)), sha(c))

    def test_unsigned(self):
        apk = make_apk(self.p("e.apk"), axml("p.q", 1, "1"))
        self.assertIsNone(h.effective_signer(h.apk_signers(apk)))

    def test_corrupt_block_sizes(self):
        apk = make_apk(self.p("f.apk"), axml("p.q", 1, "1"), pairs=[(h.SIG_V2, scheme_value(fake_cert("x")))])
        with open(apk, "rb") as f:
            data = bytearray(f.read())
        start = data.find(struct.pack("<I", h.SIG_V2)) - 8 - 8
        struct.pack_into("<Q", data, start, 1)          # first size word no longer matches the second
        with open(apk, "wb") as f:
            f.write(bytes(data))
        with self.assertRaises(h.VerifyFailed):
            h.apk_signers(apk)


class TestInspectAndPins(TmpDir):
    def apk(self, name="s.apk", pkg="org.smarttube.beta", vc=2475, vn="32.85", abis=("arm64-v8a",), cert=None):
        cert = cert or fake_cert("smarttube")
        return make_apk(self.p(name), axml(pkg, vc, vn), abis=abis, v1=cert,
                        pairs=[(h.SIG_V2, scheme_value(cert))])

    def pin_for(self, info, **over):
        a = {"id": "st", "name": "ST", "package": info["package"], "version_name": info["version_name"],
             "version_code": info["version_code"], "abi": "arm64-v8a", "url": "https://example.org/a.apk",
             "file": info["file"], "size": info["size"], "sha256": info["sha256"],
             "signer_sha256": info["signer_sha256"], "license": "MIT", "source": {}}
        a.update(over)
        return a

    def test_inspect(self):
        info = h.inspect_apk(self.apk(abis=("arm64-v8a", "x86")))
        self.assertEqual((info["package"], info["version_code"], info["version_name"]),
                         ("org.smarttube.beta", 2475, "32.85"))
        self.assertEqual(info["abis"], ["arm64-v8a", "x86"])
        self.assertEqual(info["signer_sha256"], sha(fake_cert("smarttube")))

    def test_verify_against_pin(self):
        info = h.inspect_apk(self.apk())
        h.verify_against_pin(info, self.pin_for(info))
        for key, value in (("sha256", "0" * 64), ("version_code", 1), ("package", "org.smarttube.stable"),
                           ("signer_sha256", "1" * 64), ("size", 1)):
            with self.assertRaises(h.VerifyFailed, msg=key):
                h.verify_against_pin(info, self.pin_for(info, **{key: value}))

    def test_verify_refuses_32bit_only_native_code(self):
        info = h.inspect_apk(self.apk(abis=("armeabi-v7a",)))
        with self.assertRaises(h.VerifyFailed):
            h.verify_against_pin(info, self.pin_for(info))

    def test_new_release_rules(self):
        old = h.inspect_apk(self.apk("old.apk", vc=2474, vn="32.83"))
        pin = self.pin_for(old)
        new = h.inspect_apk(self.apk("new.apk", vc=2475, vn="32.85"))
        official = {"sha256": new["sha256"], "size": new["size"]}
        h.check_new_release(pin, new, official)                                  # newer, same signer
        with self.assertRaises(h.VerifyFailed):
            h.check_new_release(pin, new, {"sha256": "0" * 64})                  # not the official bytes
        with self.assertRaises(h.Refused):
            h.check_new_release(pin, old, {})                                    # same build without --force
        h.check_new_release(pin, old, {}, force=True)
        with self.assertRaises(h.Refused):
            h.check_new_release(self.pin_for(new), old, {}, force=True)          # downgrade, even forced
        other = h.inspect_apk(self.apk("other.apk", vc=2476, cert=fake_cert("someone else")))
        with self.assertRaises(h.Refused):
            h.check_new_release(pin, other, {})                                  # new signer refused...
        h.check_new_release(pin, other, {}, accept_new_signer=True)              # ...unless accepted
        stable = h.inspect_apk(self.apk("stable.apk", pkg="org.smarttube.stable", vc=2476))
        with self.assertRaises(h.Refused):
            h.check_new_release(pin, stable, {}, accept_new_signer=True)         # another package, never

    def test_install_action(self):
        pin = {"version_code": 100}
        self.assertEqual(h.install_action(pin, None), "install")
        self.assertEqual(h.install_action(pin, 99), "update")
        self.assertEqual(h.install_action(pin, 100), "skip-same")
        self.assertEqual(h.install_action(pin, 101), "skip-newer")

    def write_pins(self, apps):
        path = self.p("pins.json")
        with open(path, "w", encoding="utf-8") as f:
            json.dump({"schema": 1, "apps": apps}, f)
        return path

    def test_pin_file_validation(self):
        info = h.inspect_apk(self.apk())
        good = self.pin_for(info)
        h.load_pins(self.write_pins([good]))
        bad_cases = [dict(good, sha256="ABC"), dict(good, url="http://example.org/a.apk"),
                     dict(good, file="../evil.apk"), dict(good, version_code="2475")]
        missing = dict(good)
        del missing["signer_sha256"]
        bad_cases.append(missing)
        for bad in bad_cases:
            with self.assertRaises(h.Refused):
                h.load_pins(self.write_pins([bad]))
        with self.assertRaises(h.Refused):
            h.load_pins(self.write_pins([good, dict(good)]))                     # duplicate id
        h.load_pins(self.write_pins([dict(good, home=True), dict(good, id="other")]))
        with self.assertRaises(h.Refused):
            h.load_pins(self.write_pins([dict(good, home="yes")]))              # not a boolean
        with self.assertRaises(h.Refused):
            h.load_pins(self.write_pins([dict(good, home=True), dict(good, id="other", home=True)]))


# ───────────────────────── a box behind adb, simulated ─────────────────────────

MOVIE = "tv.h96.movielauncher"


def fake_adb(state):
    """An Adb whose box is `state`: packages {name: (versionCode, versionName)}, the HOME holders,
    the deviceidle list and global settings. Every call is logged in state['log']."""
    class FakeAdb(h.Adb):
        def __init__(self, serial, adb="adb"):
            self.serial, self.adb = serial, adb

        def connect(self):
            state["log"].append(("connect",))

        def run(self, *args, timeout=600, check=True):
            state["log"].append(args)
            rc, out = box_answer(state, args)
            if check and rc != 0:
                raise h.NetError(out)
            return rc, out
    return FakeAdb


def box_answer(state, args):
    if args[0] == "install":
        info = h.inspect_apk(args[-1])
        state["packages"][info["package"]] = (info["version_code"], info["version_name"])
        return 0, "Performing Streamed Install\nSuccess"
    assert args[0] == "shell", args
    cmd = args[1]
    w = cmd.split()
    if cmd == "getprop ro.product.cpu.abilist":
        return 0, "arm64-v8a"
    if cmd == "getprop ro.build.fingerprint":
        return 0, "h96/h96proplus/h96proplus:15/AP4A/1:userdebug/test-keys"
    if cmd == "uname -v":
        return 0, "#112 SMP PREEMPT"
    if w[:2] == ["dumpsys", "package"]:
        p = state["packages"].get(w[2])
        return 0, (f"Packages:\n  Package [{w[2]}] (5d1c2a3):\n    versionCode={p[0]} minSdk=26 targetSdk=35\n"
                   f"    versionName={p[1]}\n" if p else "")
    if w[:5] == ["cmd", "role", "get-role-holders", "--user", "0"] and w[5] == h.HOME_ROLE:
        return 0, ";".join(state["home"])
    if w[:5] == ["cmd", "role", "add-role-holder", "--user", "0"] and w[5] == h.HOME_ROLE:
        if w[6] not in state["packages"]:
            return 255, "java.lang.IllegalArgumentException: Unknown package: " + w[6]
        if not state.get("role_ignores_changes"):
            state["home"] = [w[6]]
        return 0, ""
    if w[:3] == ["cmd", "deviceidle", "whitelist"]:
        if len(w) == 4:
            (state["whitelist"].add if w[3][0] == "+" else state["whitelist"].discard)(w[3][1:])
            return 0, "Added: " + w[3][1:]
        return 0, "\n".join(f"user,{p},10123" for p in sorted(state["whitelist"]))
    if w[:3] == ["settings", "put", "global"]:
        state["settings"][w[3]] = w[4]
        return 0, ""
    if w[:3] == ["settings", "get", "global"]:
        return 0, state["settings"].get(w[3], "null")
    raise AssertionError("unexpected adb call: " + cmd)


class TestBoxCommands(TmpDir):
    def setUp(self):
        super().setUp()
        self.state = {"packages": {MOVIE: (1, "0.1")}, "home": [MOVIE], "whitelist": set(),
                      "settings": {}, "log": []}
        self.addCleanup(setattr, h, "Adb", h.Adb)
        h.Adb = fake_adb(self.state)
        self.apks = os.path.join(self.tmp, "apks")
        os.makedirs(self.apks)
        apps = [self.pinned("launcher", "org.example.launcher", 136, "1.1.2", home=True),
                self.pinned("player", "org.example.player", 50, "5.0")]
        self.pins = os.path.join(self.tmp, "pins.json")
        manual = [{"id": "alfa", "name": "Alfa", "package": h.ALFA, "note": "by hand"}]
        with open(self.pins, "w", encoding="utf-8") as f:
            json.dump({"schema": 1, "apps": apps, "manual": manual}, f)

    def pinned(self, app_id, pkg, vc, vn, **over):
        cert = fake_cert(app_id)
        path = make_apk(os.path.join(self.apks, f"{app_id}.apk"), axml(pkg, vc, vn), v1=cert,
                        pairs=[(h.SIG_V2, scheme_value(cert))])
        info = h.inspect_apk(path)
        pin = {"id": app_id, "name": app_id, "package": pkg, "version_name": vn, "version_code": vc,
               "abi": "arm64-v8a", "url": f"https://example.org/{app_id}.apk", "file": f"{app_id}.apk",
               "size": info["size"], "sha256": info["sha256"], "signer_sha256": info["signer_sha256"],
               "license": "MIT", "source": {}}
        pin.update(over)
        return pin

    def main(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = h.main(["--pins", self.pins, *argv])
        return rc, out.getvalue() + err.getvalue()

    def calls(self, word):
        return [c for c in self.state["log"] if any(word in str(a) for a in c)]

    def test_install_makes_the_pinned_launcher_home(self):
        rc, out = self.main("install", "--serial", "box:5555", "--dir", self.apks)
        self.assertEqual(rc, 0, out)
        self.assertEqual(self.state["packages"]["org.example.launcher"], (136, "1.1.2"))
        self.assertEqual(self.state["packages"]["org.example.player"], (50, "5.0"))
        self.assertEqual(self.state["home"], ["org.example.launcher"])
        self.assertIn(f"add-role-holder --user 0 {h.HOME_ROLE} {MOVIE}", out)       # the undo command
        rc, out = self.main("install", "--serial", "box:5555", "--dir", self.apks)
        self.assertEqual(rc, 0, out)
        self.assertIn("already the home screen", out)
        self.assertEqual(len(self.calls("add-role-holder")), 1)

    def test_keep_home_and_only_leave_the_home_screen_alone(self):
        rc, out = self.main("install", "--serial", "box:5555", "--dir", self.apks, "--keep-home")
        self.assertEqual((rc, self.state["home"]), (0, [MOVIE]), out)
        rc, out = self.main("install", "--serial", "box:5555", "--dir", self.apks, "--only", "player")
        self.assertEqual((rc, self.state["home"]), (0, [MOVIE]), out)
        self.assertEqual(self.calls("add-role-holder"), [])

    def test_home_change_is_verified(self):
        self.state["role_ignores_changes"] = True
        rc, out = self.main("install", "--serial", "box:5555", "--dir", self.apks)
        self.assertEqual(rc, 5, out)
        self.assertIn("after the change the home screen is " + MOVIE, out)

    def test_tune_sets_the_exemption_and_turns_the_freezer_off(self):
        rc, out = self.main("tune", "--serial", "box:5555")
        self.assertEqual(rc, 0, out)
        self.assertIn("not installed", out)
        self.assertEqual((self.state["whitelist"], self.state["settings"]), (set(), {}))
        self.state["packages"][h.ALFA] = (20260809, "1.5.0")
        rc, out = self.main("tune", "--serial", "box:5555", "--keep-freezer")
        self.assertEqual((rc, self.state["whitelist"], self.state["settings"]), (0, {h.ALFA}, {}), out)
        rc, out = self.main("tune", "--serial", "box:5555")
        self.assertEqual((rc, self.state["settings"]), (0, {h.FREEZER: "disabled"}), out)
        self.assertIn(f"settings put global {h.FREEZER} device_default", out)

    def test_status_reads_and_changes_nothing(self):
        self.state["packages"]["org.example.player"] = (49, "4.9")
        self.state["packages"][h.ALFA] = (20260809, "1.5.0")
        rc, out = self.main("status", "--serial", "box:5555")
        self.assertEqual(rc, 0, out)
        self.assertIn("launcher        - (-): not installed", out)
        self.assertIn("player          4.9 (49): older than the pin 5.0 (50)", out)
        self.assertIn("alfa            1.5.0 (20260809), installed by hand", out)
        self.assertIn(f"home screen     {MOVIE} (pinned launcher: org.example.launcher)", out)
        self.assertIn("deviceidle exemption MISSING", out)
        changing = ("install", "add-role-holder", "whitelist +", "settings put")
        self.assertEqual([c for c in self.state["log"] if any(w in " ".join(c) for w in changing)], [])


class TestSources(unittest.TestCase):
    def setUp(self):
        self.text, self.json = h.http_text, h.http_json
        self.addCleanup(setattr, h, "http_text", self.text)
        self.addCleanup(setattr, h, "http_json", self.json)

    def test_github_picks_highest_matching_prerelease(self):
        def asset(name, digest="sha256:" + "a" * 64):
            return {"name": name, "browser_download_url": "https://example.org/" + name, "size": 10,
                    "digest": digest}
        h.http_json = lambda url: [
            {"prerelease": False, "assets": [asset("SmartTube_stable_32.90_arm64-v8a.apk")]},
            {"prerelease": True, "assets": [asset("SmartTube_beta_32.85_arm64-v8a.apk"),
                                            asset("SmartTube_beta_32.85_armeabi-v7a.apk")]},
            {"prerelease": True, "draft": True, "assets": [asset("SmartTube_beta_32.99_arm64-v8a.apk")]},
            {"prerelease": True, "assets": [asset("SmartTube_beta_32.9_arm64-v8a.apk")]},
        ]
        app = {"id": "st", "source": {"type": "github", "repo": "yuliskov/SmartTube", "prerelease": True,
                                      "asset_regex": r"^SmartTube_beta_(?P<ver>[0-9.]+)_arm64-v8a\.apk$"}}
        r = h.latest_release(app)
        self.assertEqual((r["version_name"], r["sha256"]), ("32.85", "a" * 64))   # 32.85 > 32.9, draft ignored

    def test_videolan(self):
        pages = {"https://get.videolan.org/vlc-android/":
                 '<a href="3.6.5/">3.6.5/</a><a href="3.7.1/">3.7.1/</a><a href="3.10.0/">3.10.0/</a>'
                 '<a href="last/">last/</a>',
                 "https://get.videolan.org/vlc-android/3.10.0/VLC-Android-3.10.0-arm64-v8a.apk.sha256":
                 "b" * 64 + " *VLC-Android-3.10.0-arm64-v8a.apk\n"}
        h.http_text = lambda url: pages[url]
        app = {"id": "vlc", "source": {"type": "videolan", "index": "https://get.videolan.org/vlc-android/",
                                       "file_pattern": "VLC-Android-{ver}-arm64-v8a.apk"}}
        r = h.latest_release(app)
        self.assertEqual((r["version_name"], r["sha256"]), ("3.10.0", "b" * 64))

    def test_fdroid_style_repo_with_string_version_codes(self):
        h.http_json = lambda url: {"packageName": "com.aurora.store", "suggestedVersionCode": "76",
                                   "packages": [{"versionCode": "76", "versionName": "4.8.4"}]}
        app = {"id": "aurora", "source": {"type": "fdroid", "repo": "https://apt.izzysoft.de/fdroid",
                                          "package": "com.aurora.store"}}
        r = h.latest_release(app)
        self.assertEqual((r["version_code"], r["version_name"], r["url"]),
                         (76, "4.8.4", "https://apt.izzysoft.de/fdroid/repo/com.aurora.store_76.apk"))


class TestCommittedPins(unittest.TestCase):
    def test_repository_pins_are_well_formed(self):
        pins = h.load_pins(h.DEFAULT_PINS)
        self.assertTrue(pins["apps"])
        for a in pins["apps"]:
            self.assertEqual(a["abi"], pins["device"]["abi"], a["id"])
            self.assertIn(a["source"]["type"], ("github", "videolan", "fdroid"), a["id"])
            self.assertTrue(a["file"].endswith(".apk") and a["url"].endswith("/" + a["file"]), a["id"])
        self.assertNotIn("org.smarttube.stable", [a["package"] for a in pins["apps"]])
        self.assertEqual([a["package"] for a in pins["apps"] if a.get("home")], ["com.klevico.monet"])


if __name__ == "__main__":
    unittest.main()
