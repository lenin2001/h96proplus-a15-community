#!/usr/bin/env python3
"""Pinned third-party applications for the H96 Pro Plus build: check, pin, fetch, verify, install.

The repository never stores third-party APKs. apps.json pins, for every application, the
official download URL, size and SHA-256, the package and version found inside the APK and the
certificate it is signed with. This tool keeps those pins honest:

  inspect APK...            package, version, target SDK, native ABIs and signing certificate
  check                     compare the pins with the latest releases on the official channels
  pin [--only ID]           move pins to the latest official release (maintainer action)
  fetch --out DIR           download the pinned APKs and verify every pinned property
  install --serial S --dir DIR [--keep-home]
                            install the verified APKs on a running box over adb and make the
                            pinned launcher ("home": true) the home screen
  tune --serial S [--keep-freezer]
                            settings Alfa's external players need on Android 15
  status --serial S         read-only: what of this list is on the box, the home screen, Alfa

Standard library only, Python 3.8+, Linux, macOS or Windows.
Exit status: 0 ok, 2 usage, 3 refused, 4 network or adb error, 5 verification failed.
"""
import argparse
import datetime
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import urllib.error
import urllib.request
import zipfile

VERSION = "0.2.0"
HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_PINS = os.path.join(HERE, "apps.json")
USER_AGENT = f"h96apps/{VERSION} (+https://github.com/lenin2001/h96proplus-a15-community)"
MIB = 1 << 20
# Android 15 refuses packages that target an older SDK unless adb asks to bypass the block.
MIN_INSTALLABLE_TARGET_SDK = 24
# The home screen is a role since Android 10; RoleManager keeps it across reboots and updates.
HOME_ROLE = "android.app.role.HOME"


class Refused(Exception):
    """A safety or consistency rule says no. Nothing was changed."""


class NetError(Exception):
    """Network or adb transport failure."""


class VerifyFailed(Exception):
    """Downloaded or installed bytes are not what the pin says."""


# ───────────────────────────── APK inspection ─────────────────────────────

ANDROID_ATTR = {0x0101021B: "versionCode", 0x0101021C: "versionName",
                0x0101020C: "minSdkVersion", 0x01010270: "targetSdkVersion"}
APK_SIG_BLOCK_MAGIC = b"APK Sig Block 42"
SIG_V2, SIG_V3, SIG_V31 = 0x7109871A, 0xF05368C0, 0x1B93AD61


def _string_pool(buf, off):
    """Strings of a ResStringPool chunk starting at `off`."""
    _, hsize, _ = struct.unpack_from("<HHI", buf, off)
    count, _styles, flags, strings_start, _ = struct.unpack_from("<IIIII", buf, off + 8)
    utf8 = bool(flags & 0x100)
    base = off + strings_start
    out = []
    for i in range(count):
        p = base + struct.unpack_from("<I", buf, off + hsize + 4 * i)[0]
        if utf8:
            n = buf[p]
            p += 2 if n & 0x80 else 1          # length in UTF-16 units, unused
            n = buf[p]
            if n & 0x80:
                n = ((n & 0x7F) << 8) | buf[p + 1]
                p += 2
            else:
                p += 1
            out.append(buf[p:p + n].decode("utf-8", "replace"))
        else:
            n = struct.unpack_from("<H", buf, p)[0]
            p += 2
            if n & 0x8000:
                n = ((n & 0x7FFF) << 16) | struct.unpack_from("<H", buf, p)[0]
                p += 2
            out.append(buf[p:p + 2 * n].decode("utf-16-le", "replace"))
    return out


def parse_axml(buf):
    """Package, version and SDK levels from a binary AndroidManifest.xml."""
    if len(buf) < 8 or struct.unpack_from("<H", buf, 0)[0] != 0x0003:
        raise VerifyFailed("AndroidManifest.xml is not binary XML")
    strings, resmap, info = [], [], {}
    pos = struct.unpack_from("<H", buf, 2)[0]
    while pos + 8 <= len(buf):
        ctype, hsize, csize = struct.unpack_from("<HHI", buf, pos)
        if csize < 8 or pos + csize > len(buf):
            break
        if ctype == 0x0001:
            strings = _string_pool(buf, pos)
        elif ctype == 0x0180:
            resmap = list(struct.unpack_from(f"<{(csize - hsize) // 4}I", buf, pos + hsize))
        elif ctype == 0x0102:
            name_idx = struct.unpack_from("<I", buf, pos + 20)[0]
            a_start, a_size, a_count = struct.unpack_from("<HHH", buf, pos + 24)
            element = strings[name_idx] if name_idx < len(strings) else ""
            if element in ("manifest", "uses-sdk"):
                for k in range(a_count):
                    a = pos + hsize + a_start + k * a_size
                    _ns, aname, raw, _sz, _r0, dtype, data = struct.unpack_from("<IIIHBBI", buf, a)
                    key = ANDROID_ATTR.get(resmap[aname]) if aname < len(resmap) else None
                    if key is None and aname < len(strings) and strings[aname] in ("package", *ANDROID_ATTR.values()):
                        key = strings[aname]
                    if key is None:
                        continue
                    if dtype == 0x03:                               # string
                        value = strings[data] if data < len(strings) else ""
                    elif dtype in (0x10, 0x11):                     # int dec/hex
                        value = data
                    elif dtype == 0x01:                             # reference
                        value = f"@0x{data:08x}"
                    elif raw != 0xFFFFFFFF and raw < len(strings):
                        value = strings[raw]
                    else:
                        value = data
                    if element == "manifest" or key.endswith("SdkVersion"):
                        info.setdefault(key, value)
        pos += csize
    return info


def _der_tlv(buf, pos):
    """(tag, value_start, value_length) of the DER element at `pos`."""
    tag = buf[pos]
    n = buf[pos + 1]
    pos += 2
    if n & 0x80:
        k = n & 0x7F
        n = int.from_bytes(buf[pos:pos + k], "big")
        pos += k
    return tag, pos, n


def _pkcs7_first_cert(der):
    """DER of the first certificate in a PKCS#7 SignedData blob (JAR signature)."""
    tag, p, _ = _der_tlv(der, 0)                     # ContentInfo SEQUENCE
    if tag != 0x30:
        raise VerifyFailed("JAR signature is not a PKCS#7 ContentInfo")
    tag, p2, n = _der_tlv(der, p)                    # contentType OID
    tag, p3, _ = _der_tlv(der, p2 + n)               # [0] EXPLICIT content
    if tag != 0xA0:
        raise VerifyFailed("PKCS#7 without content")
    tag, p4, sd_len = _der_tlv(der, p3)              # SignedData SEQUENCE
    end, q = p4 + sd_len, p4
    while q < end:
        start = q
        tag, vstart, vlen = _der_tlv(der, q)
        if tag == 0xA0:                              # [0] IMPLICIT certificates
            _, cstart, clen = _der_tlv(der, vstart)
            return der[vstart:cstart + clen]
        q = vstart + vlen
        if q <= start:
            break
    raise VerifyFailed("PKCS#7 SignedData carries no certificate")


def _lp_items(buf, pos, end):
    """uint32-length-prefixed items between pos and end."""
    out = []
    while pos < end:
        n = struct.unpack_from("<I", buf, pos)[0]
        pos += 4
        if pos + n > end:
            raise VerifyFailed("malformed APK signing block")
        out.append((pos, n))
        pos += n
    return out


def _scheme_certs(buf, pos, length):
    """SHA-256 of the first certificate of every signer in a v2/v3 signature scheme block.

    Both schemes start every signer with length-prefixed signed data, which starts with
    length-prefixed digests followed by length-prefixed certificates. What follows differs
    (v3 has minSdk/maxSdk words), so only that common prefix is parsed.
    """
    certs = []
    signers_len = struct.unpack_from("<I", buf, pos)[0]
    if 4 + signers_len > length:
        raise VerifyFailed("malformed APK signing block")
    for spos, slen in _lp_items(buf, pos + 4, pos + 4 + signers_len):
        sd_len = struct.unpack_from("<I", buf, spos)[0]                  # signed data
        sd_pos = spos + 4
        if 4 + sd_len > slen:
            raise VerifyFailed("malformed APK signer")
        digests_len = struct.unpack_from("<I", buf, sd_pos)[0]
        cpos = sd_pos + 4 + digests_len
        certs_len = struct.unpack_from("<I", buf, cpos)[0]
        items = _lp_items(buf, cpos + 4, cpos + 4 + certs_len)
        if items:
            cp, cl = items[0]
            certs.append(hashlib.sha256(buf[cp:cp + cl]).hexdigest())
    return certs


def apk_signers(path):
    """{'v1'|'v2'|'v3'|'v3.1': [cert SHA-256, ...]} for the APK at `path`."""
    with open(path, "rb") as f:
        data = f.read()
    found = {}
    eocd = data.rfind(b"PK\x05\x06", max(0, len(data) - 65557))
    if eocd < 0:
        raise VerifyFailed("not a ZIP archive")
    cd_off = struct.unpack_from("<I", data, eocd + 16)[0]
    if cd_off >= 24 and data[cd_off - 16:cd_off] == APK_SIG_BLOCK_MAGIC:
        size = struct.unpack_from("<Q", data, cd_off - 24)[0]
        start = cd_off - size - 8
        if start < 0 or struct.unpack_from("<Q", data, start)[0] != size:
            raise VerifyFailed("APK signing block sizes disagree")
        pos, end = start + 8, cd_off - 24
        while pos + 12 <= end:
            plen, pid = struct.unpack_from("<QI", data, pos)
            vpos, vlen = pos + 12, plen - 4
            name = {SIG_V2: "v2", SIG_V3: "v3", SIG_V31: "v3.1"}.get(pid)
            if name:
                found[name] = _scheme_certs(data, vpos, vlen)
            pos += 8 + plen
    with zipfile.ZipFile(path) as z:
        for n in z.namelist():
            if re.match(r"^META-INF/[^/]+\.(RSA|DSA|EC)$", n, re.I):
                found.setdefault("v1", []).append(hashlib.sha256(_pkcs7_first_cert(z.read(n))).hexdigest())
    return found


def effective_signer(signers):
    """The certificate Android checks first: v3.1, then v3, v2, v1 (signer 0)."""
    for scheme in ("v3.1", "v3", "v2", "v1"):
        if signers.get(scheme):
            return signers[scheme][0]
    return None


def inspect_apk(path):
    with zipfile.ZipFile(path) as z:
        names = z.namelist()
        if "AndroidManifest.xml" not in names:
            raise VerifyFailed(f"{path}: no AndroidManifest.xml")
        info = parse_axml(z.read("AndroidManifest.xml"))
    abis = sorted({n.split("/")[1] for n in names if n.startswith("lib/") and n.count("/") >= 2 and n.endswith(".so")})
    signers = apk_signers(path)
    return {"file": os.path.basename(path), "size": os.path.getsize(path), "sha256": sha256_file(path),
            "package": info.get("package"), "version_code": info.get("versionCode"),
            "version_name": info.get("versionName"), "min_sdk": info.get("minSdkVersion"),
            "target_sdk": info.get("targetSdkVersion"), "abis": abis,
            "signer_sha256": effective_signer(signers), "signers": signers}


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(MIB), b""):
            h.update(b)
    return h.hexdigest()


# ───────────────────────────── network ─────────────────────────────

def _open(url, timeout=60):
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    try:
        return urllib.request.urlopen(req, timeout=timeout)
    except (urllib.error.URLError, OSError) as e:
        raise NetError(f"{url}: {e}")


def http_text(url):
    with _open(url) as r:
        return r.read().decode("utf-8", "replace")


def http_json(url):
    try:
        return json.loads(http_text(url))
    except ValueError as e:
        raise NetError(f"{url}: not JSON ({e})")


def download(url, dest):
    """Stream `url` to `dest` through a temporary file; return (size, sha256)."""
    tmp = dest + ".part"
    h, size = hashlib.sha256(), 0
    try:
        with _open(url, timeout=120) as r, open(tmp, "wb") as f:
            for b in iter(lambda: r.read(MIB), b""):
                f.write(b)
                h.update(b)
                size += len(b)
    except Exception:
        if os.path.exists(tmp):
            os.remove(tmp)
        raise
    os.replace(tmp, dest)
    return size, h.hexdigest()


def _vkey(v):
    return tuple(int(x) for x in re.findall(r"\d+", v))


def latest_release(app):
    """Latest official release of `app`: version_name, url, file, sha256 (or None), checksum source."""
    src = app.get("source") or {}
    kind = src.get("type")
    if kind == "github":
        rels = http_json(f"https://api.github.com/repos/{src['repo']}/releases?per_page=30")
        want_pre = bool(src.get("prerelease", False))
        best = None
        for rel in rels:
            if rel.get("draft") or bool(rel.get("prerelease")) != want_pre:
                continue
            for a in rel.get("assets") or []:
                m = re.match(src["asset_regex"], a.get("name", ""))
                if not m:
                    continue
                cand = {"version_name": m.group("ver"), "url": a["browser_download_url"], "file": a["name"],
                        "size": a.get("size"), "sha256": None, "checksum_source": None}
                digest = a.get("digest") or ""
                if digest.startswith("sha256:"):
                    cand["sha256"], cand["checksum_source"] = digest[7:].lower(), "GitHub release asset digest"
                if best is None or _vkey(cand["version_name"]) > _vkey(best["version_name"]):
                    best = cand
        if best is None:
            raise Refused(f"{app['id']}: no release asset matches {src['asset_regex']}")
        return best
    if kind == "videolan":
        index = src["index"].rstrip("/") + "/"
        versions = re.findall(r'href="(\d+(?:\.\d+)+)/"', http_text(index))
        if not versions:
            raise Refused(f"{app['id']}: no versions listed at {index}")
        ver = max(versions, key=_vkey)
        name = src["file_pattern"].format(ver=ver)
        url = f"{index}{ver}/{name}"
        line = http_text(url + ".sha256").split()
        if not line or not re.match(r"^[0-9a-fA-F]{64}$", line[0]):
            raise Refused(f"{app['id']}: malformed {url}.sha256")
        return {"version_name": ver, "url": url, "file": name, "size": None, "sha256": line[0].lower(),
                "checksum_source": "VideoLAN .sha256 file next to the APK"}
    if kind == "fdroid":
        # any F-Droid style repository: f-droid.org itself or IzzyOnDroid (which serves the
        # developer-signed APK where f-droid.org re-signs with its own key)
        repo, pkg = src["repo"].rstrip("/"), src["package"]
        d = http_json(f"{repo}/api/v1/packages/{pkg}")
        try:
            vc = int(d.get("suggestedVersionCode"))
        except (TypeError, ValueError):
            raise Refused(f"{app['id']}: {repo} lists no suggested version for {pkg}")
        vn = next((p["versionName"] for p in d.get("packages", []) if str(p.get("versionCode")) == str(vc)), None)
        if vn is None:
            raise Refused(f"{app['id']}: {repo} lists no version name for {pkg} {vc}")
        name = f"{pkg}_{vc}.apk"
        return {"version_name": vn, "version_code": vc, "url": f"{repo}/repo/{name}", "file": name,
                "size": None, "sha256": None, "checksum_source": None}
    raise Refused(f"{app['id']}: no automatic source")


# ───────────────────────────── pins ─────────────────────────────

PIN_KEYS = ("id", "name", "package", "version_name", "version_code", "abi", "url", "file", "size", "sha256",
            "signer_sha256", "license", "source")


def load_pins(path):
    try:
        with open(path, encoding="utf-8") as f:
            pins = json.load(f)
    except (OSError, ValueError) as e:
        raise Refused(f"cannot read pins {path}: {e}")
    if pins.get("schema") != 1 or not isinstance(pins.get("apps"), list):
        raise Refused(f"{path}: unknown pin format")
    seen = set()
    for a in pins["apps"]:
        for k in PIN_KEYS:
            if k not in a:
                raise Refused(f"pin {a.get('id', '?')}: missing '{k}'")
        if a["id"] in seen:
            raise Refused(f"pin {a['id']} appears twice")
        seen.add(a["id"])
        if not re.match(r"^[0-9a-f]{64}$", a["sha256"]) or not re.match(r"^[0-9a-f]{64}$", a["signer_sha256"]):
            raise Refused(f"pin {a['id']}: hashes must be 64 lowercase hex digits")
        if not isinstance(a["size"], int) or not isinstance(a["version_code"], int):
            raise Refused(f"pin {a['id']}: size and version_code must be integers")
        if not re.match(r"^[A-Za-z0-9._-]+\.apk$", a["file"]) or not a["url"].startswith("https://"):
            raise Refused(f"pin {a['id']}: unsafe file name or non-HTTPS URL")
        if not isinstance(a.get("home", False), bool):
            raise Refused(f"pin {a['id']}: 'home' must be true or false")
    homes = [a["id"] for a in pins["apps"] if a.get("home")]
    if len(homes) > 1:
        raise Refused("only one pinned app can be the home screen, found: " + ", ".join(homes))
    return pins


def save_pins(path, pins):
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8", newline="\n") as f:
        json.dump(pins, f, ensure_ascii=False, indent=2)
        f.write("\n")
    os.replace(tmp, path)


def select(pins, only):
    apps = pins["apps"]
    if not only:
        return apps
    ids = {a["id"] for a in apps}
    unknown = [i for i in only if i not in ids]
    if unknown:
        raise Refused("unknown app id: " + ", ".join(unknown))
    return [a for a in apps if a["id"] in only]


def verify_against_pin(info, app):
    """Every pinned property of an APK, or VerifyFailed listing what differs."""
    bad = []
    for key in ("size", "sha256", "package", "version_code", "signer_sha256"):
        if info.get(key) != app.get(key):
            bad.append(f"{key}: pinned {app.get(key)!r}, file {info.get(key)!r}")
    if info["abis"] and app["abi"] not in info["abis"]:
        bad.append(f"native code only for {', '.join(info['abis'])}, device needs {app['abi']}")
    if bad:
        raise VerifyFailed(f"{app['id']} ({info['file']}): " + "; ".join(bad))


def check_new_release(app, info, latest, accept_new_signer=False, force=False):
    """Rules a newly downloaded official release must pass before it may replace a pin."""
    if latest.get("sha256") and info["sha256"] != latest["sha256"]:
        raise VerifyFailed(f"{app['id']}: download {info['sha256']} != official {latest['sha256']}")
    if latest.get("size") and info["size"] != latest["size"]:
        raise VerifyFailed(f"{app['id']}: download is {info['size']} bytes, the channel says {latest['size']}")
    if info["package"] != app["package"]:
        raise Refused(f"{app['id']}: the new APK is {info['package']}, the pin is {app['package']}")
    if not isinstance(info["version_code"], int):
        raise Refused(f"{app['id']}: versionCode could not be read")
    if info["version_code"] < app["version_code"] or (info["version_code"] == app["version_code"] and not force):
        raise Refused(f"{app['id']}: versionCode {info['version_code']} is not newer than the pin "
                      f"({app['version_code']}); use --force to re-pin the same build")
    if info["abis"] and app["abi"] not in info["abis"]:
        raise Refused(f"{app['id']}: the new APK has native code only for {', '.join(info['abis'])}")
    if info["signer_sha256"] != app["signer_sha256"] and not accept_new_signer:
        raise Refused(f"{app['id']}: signed by {info['signer_sha256']}, the pin says {app['signer_sha256']}. "
                      "A changed signer cannot update an installed copy and may mean a forged file. "
                      "Confirm the new certificate with the developer, then rerun with --accept-new-signer.")


# ───────────────────────────── adb ─────────────────────────────

class Adb:
    def __init__(self, serial, adb="adb"):
        self.serial, self.adb = serial, adb
        if not shutil.which(adb) and not os.path.isfile(adb):
            raise NetError(f"adb not found ({adb}); install Android platform-tools or pass --adb")

    def run(self, *args, timeout=600, check=True):
        try:
            p = subprocess.run([self.adb, "-s", self.serial, *args], capture_output=True, text=True,
                               timeout=timeout)
        except subprocess.TimeoutExpired:
            raise NetError(f"adb {' '.join(args)}: no answer within {timeout} s")
        out = (p.stdout + p.stderr).strip()
        if check and p.returncode != 0:
            raise NetError(f"adb {' '.join(args)} failed: {out[-300:]}")
        return p.returncode, out

    def shell(self, cmd, **kw):
        return self.run("shell", cmd, **kw)[1]

    def connect(self):
        if ":" in self.serial:
            subprocess.run([self.adb, "connect", self.serial], capture_output=True, text=True, timeout=30)
        rc, state = self.run("get-state", check=False, timeout=30)
        if state.strip() != "device":
            if "unauthorized" in state:
                raise NetError("the box has not authorised this computer yet: confirm the 'Allow debugging?' "
                               "dialog on the TV (tick 'Always allow'), then run the command again")
            raise NetError(f"{self.serial} is not reachable over adb ({state.strip() or 'no answer'})")

    def package_version(self, package):
        """(versionCode, versionName) of the installed package, (None, None) if it is absent.
        For an updated system app the first entry dumpsys prints is the active (updated) one."""
        out = self.shell(f"dumpsys package {package}", check=False)
        vc = re.search(r"versionCode=(\d+)", out)
        vn = re.search(r"versionName=(\S+)", out)
        return (int(vc.group(1)) if vc else None), (vn.group(1) if vn and vc else None)

    def installed_version(self, package):
        return self.package_version(package)[0]

    def home_holders(self):
        """Packages holding the HOME role for user 0 (normally exactly one)."""
        out = self.run("shell", f"cmd role get-role-holders --user 0 {HOME_ROLE}", timeout=60)[1]
        return [p.strip() for p in out.split(";") if p.strip()]

    def set_home(self, package):
        self.run("shell", f"cmd role add-role-holder --user 0 {HOME_ROLE} {package}", timeout=60)


def install_action(app, installed_vc):
    """'install', 'update', 'skip-same' or 'skip-newer' for a pinned app and the installed versionCode."""
    if installed_vc is None:
        return "install"
    if installed_vc == app["version_code"]:
        return "skip-same"
    if installed_vc > app["version_code"]:
        return "skip-newer"
    return "update"


# ───────────────────────────── commands ─────────────────────────────

def cmd_inspect(args):
    for p in args.apk:
        print(json.dumps(inspect_apk(p), ensure_ascii=False, indent=1))


def cmd_check(args):
    pins = load_pins(args.pins)
    outdated = 0
    for app in select(pins, args.only):
        try:
            latest = latest_release(app)
        except (NetError, Refused) as e:
            print(f"{app['id']:<15} pinned {app['version_name']:<10} latest: unknown ({e})")
            continue
        newer = _vkey(latest["version_name"]) > _vkey(app["version_name"])
        outdated += newer
        state = "UPDATE AVAILABLE" if newer else "up to date"
        print(f"{app['id']:<15} pinned {app['version_name']:<10} latest {latest['version_name']:<10} {state}")
    for m in pins.get("manual", []):
        print(f"{m['id']:<15} manual: {m.get('note', '')}")
    return 1 if outdated and args.fail_if_outdated else 0


def cmd_pin(args):
    pins = load_pins(args.pins)
    os.makedirs(args.work, exist_ok=True)
    changed = False
    for app in select(pins, args.only):
        latest = latest_release(app)
        if _vkey(latest["version_name"]) <= _vkey(app["version_name"]) and not args.force:
            print(f"{app['id']}: pin {app['version_name']} is current")
            continue
        dest = os.path.join(args.work, latest["file"])
        print(f"{app['id']}: downloading {latest['version_name']} from {latest['url']}")
        download(latest["url"], dest)
        info = inspect_apk(dest)
        check_new_release(app, info, latest, accept_new_signer=args.accept_new_signer, force=args.force)
        if latest.get("version_code") is not None and latest["version_code"] != info["version_code"]:
            raise VerifyFailed(f"{app['id']}: channel says versionCode {latest['version_code']}, "
                               f"the APK says {info['version_code']}")
        old = f"{app['version_name']} ({app['version_code']})"
        signer_note = ("signer unchanged" if info["signer_sha256"] == app["signer_sha256"]
                       else f"NEW SIGNER {info['signer_sha256']} (accepted explicitly)")
        app.update({"version_name": latest["version_name"], "version_code": info["version_code"],
                    "url": latest["url"], "file": latest["file"], "size": info["size"], "sha256": info["sha256"],
                    "signer_sha256": info["signer_sha256"], "target_sdk": info["target_sdk"],
                    "checksum_source": latest["checksum_source"] or app.get("checksum_source"),
                    "pinned": datetime.date.today().isoformat(),
                    "device_test": "не проверялась на приставке"})
        changed = True
        print(f"{app['id']}: {old} -> {app['version_name']} ({app['version_code']}), "
              f"sha256 {info['sha256'][:16]}..., {signer_note}")
    if changed:
        pins["updated"] = datetime.date.today().isoformat()
        save_pins(args.pins, pins)
        print(f"pins written to {args.pins}; review the diff and commit it")


def fetch_one(app, out):
    dest = os.path.join(out, app["file"])
    if os.path.isfile(dest) and os.path.getsize(dest) == app["size"] and sha256_file(dest) == app["sha256"]:
        print(f"{app['id']}: {app['file']} already present")
    else:
        print(f"{app['id']}: downloading {app['version_name']} ({app['size'] / MIB:.1f} MiB)")
        size, sha = download(app["url"], dest)
        if size != app["size"] or sha != app["sha256"]:
            os.remove(dest)
            raise VerifyFailed(f"{app['id']}: got {size} bytes {sha}, pinned {app['size']} {app['sha256']}")
    info = inspect_apk(dest)
    verify_against_pin(info, app)
    print(f"{app['id']}: OK {info['package']} {info['version_name']} ({info['version_code']}), "
          f"signer {info['signer_sha256'][:16]}...")
    return dest, info


def cmd_fetch(args):
    pins = load_pins(args.pins)
    os.makedirs(args.out, exist_ok=True)
    for app in select(pins, args.only):
        fetch_one(app, args.out)
    print(f"all verified APKs are in {args.out}")


def cmd_install(args):
    pins = load_pins(args.pins)
    apps = select(pins, args.only)
    # every file is verified against its pin before anything is sent to the box
    ready = []
    for app in apps:
        path = os.path.join(args.dir, app["file"])
        if not os.path.isfile(path):
            raise Refused(f"{path} is missing: run 'fetch --out {args.dir}' first")
        info = inspect_apk(path)
        verify_against_pin(info, app)
        ready.append((app, path, info))
    box = Adb(args.serial, args.adb)
    box.connect()
    abilist = box.shell("getprop ro.product.cpu.abilist").split(",")
    for app, path, info in ready:
        if info["abis"] and not set(info["abis"]) & set(abilist):
            raise Refused(f"{app['id']}: APK ABIs {info['abis']} vs device {abilist}")
    for app, path, info in ready:
        action = install_action(app, box.installed_version(app["package"]))
        if action.startswith("skip"):
            why = "same version" if action == "skip-same" else "a newer version is installed"
            print(f"{app['id']}: skipped ({why})")
            continue
        flags = ["-r"]
        if isinstance(info["target_sdk"], int) and info["target_sdk"] < MIN_INSTALLABLE_TARGET_SDK:
            flags.append("--bypass-low-target-sdk-block")
        print(f"{app['id']}: {action} {app['version_name']} ...")
        rc, out = box.run("install", *flags, path, timeout=900, check=False)
        if rc != 0 or "Success" not in out:
            hint = ""
            if "INSTALL_FAILED_UPDATE_INCOMPATIBLE" in out:
                hint = (" — the installed copy is signed with a different key (another source or a mod). "
                        "Updating is impossible without uninstalling it, which deletes its data: decide yourself.")
            raise NetError(f"{app['id']}: adb install failed: {out[-300:]}{hint}")
        now_vc = box.installed_version(app["package"])
        if now_vc != app["version_code"]:
            raise VerifyFailed(f"{app['id']}: the box reports versionCode {now_vc}, pinned {app['version_code']}")
        print(f"{app['id']}: installed, versionCode {now_vc}")
    home = next((app for app, _, _ in ready if app.get("home")), None)
    if home and args.keep_home:
        print(f"{home['id']}: home screen left as it is (--keep-home): {', '.join(box.home_holders()) or 'unset'}")
    elif home:
        make_home(box, home, args.serial)
    for m in pins.get("manual", []):
        print(f"manual: {m['name']} ({m['package']}) — {m.get('note', '')}")


def make_home(box, app, serial):
    """Give the HOME role to the pinned launcher; the image's own launcher stays installed as fallback."""
    before = box.home_holders()
    if before == [app["package"]]:
        print(f"{app['id']}: already the home screen")
        return
    box.set_home(app["package"])
    after = box.home_holders()
    if after != [app["package"]]:
        raise VerifyFailed(f"{app['id']}: after the change the home screen is {', '.join(after) or 'unset'}")
    undo = (f"adb -s {serial} shell cmd role add-role-holder --user 0 {HOME_ROLE} {before[0]}" if before
            else "choose the launcher on the box when HOME asks")
    print(f"{app['id']}: now the home screen (was {', '.join(before) or 'unset'}). Undo: {undo}")


ALFA = "com.hd.videoboxalfa"
FREEZER = "cached_apps_freezer"


def cmd_tune(args):
    box = Adb(args.serial, args.adb)
    box.connect()
    if box.installed_version(ALFA) is None:
        print(f"{ALFA} is not installed: nothing to tune")
        return
    # 1. Android 15 cuts the network of background apps; Alfa's local proxy feeds external players
    #    (VLC, MX) while Alfa is in the background, so it needs the deviceidle exemption.
    box.shell(f"cmd deviceidle whitelist +{ALFA}")
    listing = box.shell("cmd deviceidle whitelist")
    if ALFA not in listing:
        raise VerifyFailed("the deviceidle exemption did not take effect")
    print(f"{ALFA}: deviceidle exemption set (survives reboot). Undo: "
          f"adb -s {args.serial} shell cmd deviceidle whitelist -{ALFA}")
    # 2. About two minutes after an external player takes the foreground, the cached-app freezer
    #    stops Alfa's process and with it the proxy: seeking dies, then the video ends early.
    #    Android has no per-app exemption, so the maintainer's unit runs with the freezer off.
    #    Public images since 2026-11-29 set the same value at boot while it is unset.
    if args.keep_freezer:
        now = box.shell(f"settings get global {FREEZER}", check=False).strip()
        print(f"{FREEZER} left as it is (--keep-freezer): {now}"
              + ("" if now == "disabled" else "; long external playback from Alfa may stop"))
        return
    box.shell(f"settings put global {FREEZER} disabled")
    if box.shell(f"settings get global {FREEZER}").strip() != "disabled":
        raise VerifyFailed(f"{FREEZER} did not change")
    print(f"{FREEZER}=disabled: the freezer is off for ALL apps, as on the maintainer's unit; reboot once "
          f"so that it surely applies. Undo: adb -s {args.serial} shell settings put global {FREEZER} "
          f"device_default (not 'delete': the image disables an unset freezer again at boot)")


def cmd_status(args):
    """Read-only report: the pinned and manual apps on the box, the home screen and Alfa's settings."""
    pins = load_pins(args.pins)
    box = Adb(args.serial, args.adb)
    box.connect()
    print(f"{'build':<15} {box.shell('getprop ro.build.fingerprint', check=False)}")
    print(f"{'kernel':<15} {box.shell('uname -v', check=False)}")
    for app in pins["apps"]:
        vc, vn = box.package_version(app["package"])
        if vc is None:
            state = "not installed"
        elif vc == app["version_code"]:
            state = "same as the pin"
        else:
            state = (f"{'older' if vc < app['version_code'] else 'newer'} than the pin "
                     f"{app['version_name']} ({app['version_code']})")
        print(f"{app['id']:<15} {vn or '-'} ({vc if vc is not None else '-'}): {state}")
    for m in pins.get("manual", []):
        vc, vn = box.package_version(m["package"])
        print(f"{m['id']:<15} " + (f"{vn or '-'} ({vc}), installed by hand" if vc is not None
                                   else "not installed (installed by hand)"))
    holders = box.home_holders()
    home = next((a for a in pins["apps"] if a.get("home")), None)
    note = ""
    if home:
        note = " (the pinned launcher)" if holders == [home["package"]] else f" (pinned launcher: {home['package']})"
    print(f"{'home screen':<15} {', '.join(holders) or 'unset'}{note}")
    if box.installed_version(ALFA) is not None:
        exempt = ALFA in box.shell("cmd deviceidle whitelist", check=False)
        freezer = box.shell(f"settings get global {FREEZER}", check=False).strip()
        print(f"{'alfa settings':<15} deviceidle exemption {'set' if exempt else 'MISSING'}, {FREEZER}={freezer}"
              + ("" if exempt and freezer == "disabled" else "  -> run: h96apps.py tune"))


def _utf8_output():
    # Pins carry Russian notes. A console prints them through the console API either way; a pipe or
    # file would otherwise get the Windows ANSI code page, which modern terminals read as mojibake.
    for s in (sys.stdout, sys.stderr):
        try:
            if not s.isatty():
                s.reconfigure(encoding="utf-8", errors="replace")
        except (AttributeError, ValueError, OSError):
            pass


def main(argv=None):
    _utf8_output()
    ap = argparse.ArgumentParser(prog="h96apps", description=__doc__.split("\n\n")[0])
    ap.add_argument("--pins", default=DEFAULT_PINS, help="pin file (default: apps.json next to this tool)")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("inspect")
    p.add_argument("apk", nargs="+")
    p = sub.add_parser("check")
    p.add_argument("--only", nargs="*")
    p.add_argument("--fail-if-outdated", action="store_true")
    p = sub.add_parser("pin")
    p.add_argument("--only", nargs="*")
    p.add_argument("--work", required=True, help="download directory for the new APKs")
    p.add_argument("--accept-new-signer", action="store_true")
    p.add_argument("--force", action="store_true", help="re-pin even when the version did not change")
    p = sub.add_parser("fetch")
    p.add_argument("--only", nargs="*")
    p.add_argument("--out", required=True)
    for name in ("install", "tune", "status"):
        p = sub.add_parser(name)
        p.add_argument("--serial", required=True, help="the box over network adb, e.g. 192.168.1.50:5555")
        p.add_argument("--adb", default="adb")
        if name == "install":
            p.add_argument("--dir", required=True, help="directory filled by 'fetch'")
            p.add_argument("--only", nargs="*")
            p.add_argument("--keep-home", action="store_true",
                           help="do not make the pinned launcher the home screen")
        if name == "tune":
            p.add_argument("--keep-freezer", action="store_true",
                           help="leave the cached-app freezer on (system-wide setting)")
    args = ap.parse_args(argv)
    handlers = {"inspect": cmd_inspect, "check": cmd_check, "pin": cmd_pin, "fetch": cmd_fetch,
                "install": cmd_install, "tune": cmd_tune, "status": cmd_status}
    try:
        return handlers[args.cmd](args) or 0
    except Refused as e:
        print(f"REFUSED: {e}", file=sys.stderr)
        return 3
    except NetError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 4
    except VerifyFailed as e:
        print(f"VERIFY FAILED: {e}", file=sys.stderr)
        return 5


if __name__ == "__main__":
    sys.exit(main())
