# SPDX-License-Identifier: GPL-3.0-or-later
import plistlib
import posixpath
import re
import stat
import struct
import sys
import xml.parsers.expat
import zipfile
import zlib

# Mach-O interface values and layouts from the SDK headers mach/machine.h
# (CPU types), mach-o/fat.h (fat_header, fat_arch) and mach-o/loader.h
# (mach_header_64, load_command and encryption_info_command[_64]).
ARM64 = 0x0100000C
MH_MAGIC_64 = 0xFEEDFACF
FAT_MAGIC = 0xCAFEBABE
LC_ENCRYPTION_INFO = 0x21
LC_ENCRYPTION_INFO_64 = 0x2C


def fail(message, code=1):
    print("error: " + message, file=sys.stderr)
    sys.exit(code)


def member(archive, members, root, name, code):
    # Resolve an in-bundle link the same way as the install-ipa.sh extractor.
    seen = set()
    path = root + name
    while path.startswith(root) and path not in seen:
        seen.add(path)
        try:
            info = members[path]
        except KeyError:
            fail(f"missing {path}", code)
        if not stat.S_ISLNK(info.external_attr >> 16):
            return info
        if info.file_size > 4096:
            break
        target = archive.read(info).decode("utf-8")
        path = posixpath.normpath(posixpath.join(posixpath.dirname(path), target))
    fail(f"invalid link for {name}", code)


def read_at(stream, offset, size, end):
    if offset + size > end:
        fail("truncated Mach-O executable")
    stream.seek(offset)
    data = stream.read(size)
    if len(data) != size:
        fail("truncated Mach-O executable")
    return data


def check_slice(stream, offset, size):
    end = offset + size
    header = read_at(stream, offset, 8, end)
    if struct.unpack("<II", header) != (MH_MAGIC_64, ARM64):
        fail("the executable has no 64-bit ARM code", 4)
    header = read_at(stream, offset + 8, 24, end)
    _, _, count, command_bytes = struct.unpack_from("<4I", header)
    offset += 32
    if command_bytes > end - offset or count > command_bytes // 8:
        fail("invalid Mach-O load command table")
    end = offset + command_bytes
    for _ in range(count):
        cmd, length = struct.unpack("<II", read_at(stream, offset, 8, end))
        if length < 8 or length > end - offset:
            fail("invalid Mach-O load command size")
        if cmd in (LC_ENCRYPTION_INFO, LC_ENCRYPTION_INFO_64):
            if length < (24 if cmd == LC_ENCRYPTION_INFO_64 else 20):
                fail("truncated encryption command")
            if struct.unpack("<I", read_at(stream, offset + 16, 4, end))[0]:
                fail("this app is encrypted. Use an unencrypted build from its developer.", 2)
        offset += length


def check_executable(stream, size):
    # Match the thin and universal formats handled by idroid-installd.
    magic, count = struct.unpack(">II", read_at(stream, 0, 8, size))
    if magic != FAT_MAGIC:
        check_slice(stream, 0, size)
        return
    if count > (size - 8) // 20 or count > 4096:
        fail("invalid universal binary architecture table")
    slices = []
    for i in range(count):
        cpu, _, start, length, _ = struct.unpack(">5I", read_at(stream, 8 + i * 20, 20, size))
        if cpu == ARM64:
            if start < 8 + count * 20 or start + length > size:
                fail("invalid arm64 slice range")
            slices.append((start, length))
    if not slices:
        fail("the executable has no 64-bit ARM code", 4)
    previous_end = 0
    for start, length in sorted(slices):
        if start < previous_end:
            fail("overlapping arm64 slices")
        check_slice(stream, start, length)
        previous_end = start + length


def member_name(path):
    return re.sub(r"^(?:\./)+", "", path)


def preflight(archive):
    apps = set()
    for path in archive.namelist():
        parts = member_name(path).split("/", 2)
        if len(parts) == 3 and parts[0] == "Payload" and parts[1].endswith(".app") and not parts[1].startswith("._"):
            apps.add(parts[1])
    if len(apps) != 1:
        fail("expected one .app directory in Payload/")
    app = apps.pop()
    root = "Payload/" + app + "/"
    # Retain ZipInfo for reading while matching the extractor's treatment of ./.
    members = {}
    for entry in archive.infolist():
        name = member_name(entry.filename)
        if entry.is_dir() or not name.startswith(root):
            continue
        if ".." in entry.filename.split("/"):
            fail("invalid app member path")
        path = posixpath.normpath(name)
        if path in members:
            fail(f"ambiguous app member: {path}")
        members[path] = entry
    plist = member(archive, members, root, "Info.plist", 1)
    if plist.file_size > 16 * 1024 * 1024:
        fail("Info.plist is too large")
    info = plistlib.loads(archive.read(plist))
    if not isinstance(info, dict):
        fail("Info.plist is not a dictionary")
    exe = info.get("CFBundleExecutable")
    if not isinstance(exe, str) or exe in ("", ".", "..") or "/" in exe or "\x00" in exe:
        fail("missing or invalid CFBundleExecutable in Info.plist", 3)
    executable = member(archive, members, root, exe, 3)
    if not executable.file_size:
        fail("empty executable: " + exe, 3)
    with archive.open(executable) as stream:
        check_executable(stream, executable.file_size)
    bundle = info.get("CFBundleIdentifier")
    if not isinstance(bundle, str) or not bundle:
        fail("missing CFBundleIdentifier in Info.plist")
    version = info.get("CFBundleShortVersionString", info.get("CFBundleVersion", "?"))
    minimum = info.get("MinimumOSVersion", "?")
    print(f"preflight: {bundle} {version} [arm64] minos={minimum} cryptid=0", file=sys.stderr)


if __name__ == "__main__":
    try:
        with zipfile.ZipFile(sys.argv[1]) as archive:
            preflight(archive)
    except (OSError, ValueError, EOFError, RuntimeError, zipfile.BadZipFile,
            plistlib.InvalidFileException, xml.parsers.expat.ExpatError, struct.error, zlib.error, OverflowError) as error:
        fail(f"cannot read IPA: {error}")
