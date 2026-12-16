#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

"""Fast PR hygiene and gpu/patches/ guardrails for iDroid.

Checks:
  1. DCO sign-off (`Signed-off-by: Name <email>`) on every commit in BASE..HEAD,
     including merge commits.
  2. SPDX-License-Identifier header (and license zone) on newly added source,
     script, and app/res XML files in BASE...HEAD, plus newly added source files
     inside added or modified gpu/patches/**/*.patch files.
  3. gpu/patches/<series>/ series manifest integrity, unnumbered <slug>.patch
     filenames, and Upstream-Status: trailers across the tree.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
from pathlib import Path, PurePosixPath
import re
import subprocess
import sys


# CONTRIBUTING.md: Signed-off-by: Your Name <you@example.com>
DCO_LINE_RE = re.compile(
    r"^Signed-off-by:\s+\S.*?\s+<[^<>\s@]+@[^<>\s@]+\.[^<>\s@]+>\s*$"
)

# Line-1 (or line-2 after #! / <?xml) SPDX header extraction.
SPDX_LINE_RE = re.compile(
    r"SPDX-License-Identifier:\s*(.+?)\s*(?:\*/|-->)?\s*$"
)

# Legacy numbered patch filename (replaced by unnumbered <slug>.patch + series manifest).
LEGACY_PATCH_PREFIX_RE = re.compile(r"^\d{4}-.*\.patch$")

# gpu/README.md: Pending, Submitted <url>, or Inappropriate [why] in the final trailer block.
TRAILER_LINE_RE = re.compile(r"^[A-Za-z][A-Za-z0-9-]*:\s+\S.*$")
UPSTREAM_STATUS_LINE_RE = re.compile(r"^Upstream-Status:(.*)$")
UPSTREAM_STATUS_VAL_RE = re.compile(
    r"^(?:Pending|Submitted\s+https?://\S+|Inappropriate\s+\[[^\[\]]*\S[^\[\]]*\])$"
)

SPDX_SOURCE_EXTS = {
    ".c",
    ".h",
    ".cpp",
    ".hpp",
    ".cc",
    ".cxx",
    ".hh",
    ".m",
    ".mm",
    ".metal",
    ".inc",
    ".s",
    ".java",
    ".go",
    ".py",
    ".sh",
    ".rs",
    ".cjs",
    ".mjs",
    ".js",
}

SKIP_PREFIXES = (
    "kernel/gen/",
    "work/",
    "build/",
    "site/",
    "assets/",
    "tests/abi/expected/",
)

SPECIAL_GIT_MODES = {"120000", "160000"}


@dataclass(frozen=True)
class DiffEntry:
    status: str
    dst_mode: str
    path: str
    old_path: str | None = None


def run_git(repo: Path, args: list[str], *, binary: bool = False):
    proc = subprocess.run(
        ["git", "-C", str(repo), *args],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if proc.returncode != 0:
        err = proc.stderr.decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"git {' '.join(args)} failed: {err}")
    if binary:
        return proc.stdout
    return proc.stdout.decode("utf-8", errors="replace")


def requires_spdx(rel_path: str) -> bool:
    if any(rel_path.startswith(prefix) for prefix in SKIP_PREFIXES):
        return False
    ext = PurePosixPath(rel_path).suffix.lower()
    if ext in SPDX_SOURCE_EXTS:
        return True
    if rel_path.startswith("app/res/") and ext == ".xml":
        return True
    return False


def is_inner_patch_source(rel_path: str) -> bool:
    ext = PurePosixPath(rel_path).suffix.lower()
    return ext in SPDX_SOURCE_EXTS


def expected_licenses(rel_path: str) -> tuple[str, ...]:
    if rel_path.startswith("gpu/patches/mesa/"):
        return ("MIT",)
    if rel_path.startswith("gpu/patches/") or rel_path.startswith("gpu/bundle/compat/"):
        return ("GPL-2.0-or-later OR LGPL-3.0-or-later",)
    if rel_path.startswith("tools/fwprep/aea/"):
        return ("MIT",)
    return ("GPL-3.0-or-later",)


def is_generated_source(lines: list[str]) -> bool:
    if not lines:
        return False
    first = lines[0].lstrip("\ufeff")
    return first.startswith("// Code generated ") and "DO NOT EDIT." in first


def extract_spdx(lines: list[str], *, is_xml: bool) -> tuple[str | None, bool]:
    """Return (spdx_expression_or_None, misplaced_later_in_file)."""
    if not lines:
        return None, False
    first = lines[0].lstrip("\ufeff")
    candidates = [first]
    if is_xml:
        if first.lstrip().startswith("<?xml"):
            if len(lines) >= 2:
                candidates = [lines[1]]
                if lines[1].lstrip().startswith("<!DOCTYPE") and len(lines) >= 3:
                    candidates.append(lines[2])
            else:
                candidates = []
    elif first.startswith("#!"):
        candidates = [lines[1]] if len(lines) >= 2 else []

    for line in candidates:
        match = SPDX_LINE_RE.search(line)
        if match:
            return match.group(1).strip(), False

    later = any("SPDX-License-Identifier:" in line for line in lines[:20])
    return None, later


def check_spdx_lines(
    label: str,
    zone_path: str,
    lines: list[str],
    *,
    is_xml: bool,
) -> str | None:
    if not any(line.strip() for line in lines):
        return None
    if is_generated_source(lines):
        return None

    allowed = expected_licenses(zone_path)
    expected_desc = " or ".join(allowed)
    spdx, misplaced = extract_spdx(lines, is_xml=is_xml)
    if spdx is None:
        if misplaced:
            pos = "line 1 (or after <?xml)" if is_xml else "line 1 (or line 2 after #!)"
            return f"{label}: SPDX-License-Identifier must be on {pos} (expected {expected_desc})"
        return f"{label}: missing SPDX-License-Identifier: {expected_desc}"
    if spdx not in allowed:
        return f"{label}: wrong SPDX-License-Identifier '{spdx}' (expected {expected_desc})"
    return None


def unquote_git_path(raw: str) -> str:
    raw = raw.strip()
    if len(raw) >= 2 and raw[0] == '"' and raw[-1] == '"':
        raw = raw[1:-1].encode("utf-8").decode("unicode_escape")
    return raw


DIFF_HEADER_PREFIXES = (
    "index ",
    "new file mode ",
    "deleted file mode ",
    "old mode ",
    "new mode ",
    "similarity index ",
    "dissimilarity index ",
    "rename from ",
    "copy from ",
    "--- ",
    "Binary files ",
    "GIT binary patch",
)


def is_real_diff_git_line(lines: list[str], idx: int) -> bool:
    if not lines[idx].startswith("diff --git "):
        return False
    if idx + 1 >= len(lines):
        return False
    return lines[idx + 1].startswith(DIFF_HEADER_PREFIXES)


def split_patch_header_and_diff(patch_text: str) -> tuple[str, list[str]]:
    """Split a git format-patch file into (header_text, diff_lines), handling CRLF and body '---'."""
    lines = patch_text.splitlines()
    n = len(lines)
    for k, line in enumerate(lines):
        if line != "---":
            continue
        m = k + 1
        while m < n and (lines[m] == "" or lines[m].startswith(" ")):
            m += 1
        if m == n or lines[m] == "-- " or is_real_diff_git_line(lines, m):
            return "\n".join(lines[:k]), lines[k + 1 :]

    for m in range(n):
        if is_real_diff_git_line(lines, m):
            return "\n".join(lines[:m]), lines[m:]
    return "\n".join(lines), []


def is_trailer_line(line: str) -> bool:
    return bool(TRAILER_LINE_RE.match(line) or UPSTREAM_STATUS_LINE_RE.match(line))


def extract_patch_trailer_lines(header: str) -> list[str]:
    """Return trailer lines from the final trailer block of a git format-patch header."""
    lines = header.splitlines()
    # Skip RFC-2822 mail headers (From/Date/Subject/MIME-Version/...) up to the first blank line.
    first_blank: int | None = None
    for idx, line in enumerate(lines):
        if line == "":
            first_blank = idx
            break
    if first_blank is None:
        return []
    body = lines[first_blank + 1 :]

    paragraphs: list[list[str]] = []
    cur: list[str] = []
    for line in body:
        if line.strip():
            cur.append(line)
        elif cur:
            paragraphs.append(cur)
            cur = []
    if cur:
        paragraphs.append(cur)
    if not paragraphs:
        return []

    # Take the trailing contiguous trailer lines from the final paragraph (allowing an
    # attribution line immediately above trailers in that paragraph, as git does).
    last_para = paragraphs[-1]
    trailers: list[str] = []
    idx = len(last_para) - 1
    while idx >= 0 and is_trailer_line(last_para[idx]):
        trailers.append(last_para[idx])
        idx -= 1
    trailers.reverse()

    # If the entire final paragraph consists solely of trailers (e.g. blank lines between
    # Upstream-Status / Signed-off-by / Co-authored-by groups), also walk back across
    # immediately preceding pure-trailer paragraphs.
    if idx < 0:
        for para in reversed(paragraphs[:-1]):
            if all(is_trailer_line(line) for line in para):
                trailers = para + trailers
            else:
                break
    return trailers


def parse_patch_new_files(patch_text: str) -> list[tuple[str, list[str]]]:
    """Return [(new_rel_path, first_added_lines), ...] for newly added files in a git patch."""
    _, lines = split_patch_header_and_diff(patch_text)
    results: list[tuple[str, list[str]]] = []
    i = 0
    n = len(lines)
    while i < n:
        if not is_real_diff_git_line(lines, i):
            i += 1
            continue
        section_start = i + 1
        j = section_start
        while j < n and not is_real_diff_git_line(lines, j):
            j += 1
        section = lines[section_start:j]
        i = j

        is_new = False
        is_binary = False
        is_special = False
        new_path: str | None = None
        hunk_idx: int | None = None

        for idx, line in enumerate(section):
            if line.startswith("@@ "):
                hunk_idx = idx
                break
            if line.startswith("new file mode "):
                is_new = True
                parts = line.split()
                if len(parts) >= 4 and parts[3] in SPECIAL_GIT_MODES:
                    is_special = True
            elif line == "--- /dev/null":
                is_new = True
            elif line.startswith("GIT binary patch") or (
                line.startswith("Binary files ") and line.endswith(" differ")
            ):
                is_binary = True
            elif line.startswith("+++ "):
                target = unquote_git_path(line[4:])
                if target != "/dev/null":
                    if target.startswith("b/"):
                        target = target[2:]
                    new_path = target

        if not is_new or is_binary or is_special or not new_path or hunk_idx is None:
            continue

        added_lines: list[str] = []
        for line in section[hunk_idx + 1 :]:
            if line.startswith("@@ ") or line == "-- ":
                break
            if line.startswith("+"):
                added_lines.append(line[1:])
                if len(added_lines) >= 20:
                    break
        if added_lines:
            results.append((new_path, added_lines))

    return results


def check_dco(repo: Path, base: str, head: str) -> tuple[int, list[str]]:
    raw = run_git(
        repo,
        [
            "log",
            "--no-show-signature",
            "--format=%H%x1f%s%x1f%(trailers:key=Signed-off-by,only=true)%x1e",
            f"{base}..{head}",
            "--",
        ],
    )
    records = [rec.strip("\n") for rec in raw.split("\x1e") if rec.strip("\n")]
    errors: list[str] = []
    for rec in records:
        parts = rec.split("\x1f", 2)
        if len(parts) != 3:
            continue
        sha, subject, trailers = parts
        valid = any(
            DCO_LINE_RE.match(line.strip())
            for line in trailers.splitlines()
            if line.strip()
        )
        if not valid:
            errors.append(f"commit {sha[:12]} ({subject}): missing valid Signed-off-by trailer")
    return len(records), errors


def parse_diff_raw_z(raw: bytes) -> list[DiffEntry]:
    tokens = raw.decode("utf-8", errors="surrogateescape").split("\x00")
    entries: list[DiffEntry] = []
    i = 0
    n = len(tokens)
    while i < n:
        meta = tokens[i]
        if not meta:
            i += 1
            continue
        if not meta.startswith(":"):
            raise RuntimeError(f"unexpected git diff --raw token: {meta!r}")
        fields = meta[1:].split()
        if len(fields) < 5:
            raise RuntimeError(f"malformed git diff --raw header: {meta!r}")
        dst_mode = fields[1]
        status = fields[4]
        i += 1
        if status[0] in ("R", "C"):
            if i + 1 >= n:
                break
            old_path = tokens[i]
            path = tokens[i + 1]
            i += 2
        else:
            if i >= n:
                break
            old_path = None
            path = tokens[i]
            i += 1
        entries.append(DiffEntry(status=status, dst_mode=dst_mode, path=path, old_path=old_path))
    return entries


def check_diff_spdx(
    repo: Path, base: str, head: str
) -> tuple[int, int, list[str]]:
    raw = run_git(
        repo,
        [
            "diff",
            "--no-ext-diff",
            "--no-textconv",
            "--no-color",
            "-M",
            "--raw",
            "-z",
            f"{base}...{head}",
            "--",
        ],
        binary=True,
    )
    entries = parse_diff_raw_z(raw)
    checked_added = 0
    checked_patches = 0
    errors: list[str] = []
    merge_base: str | None = None

    for entry in entries:
        if entry.dst_mode in SPECIAL_GIT_MODES:
            continue
        code = entry.status[0]

        if code in ("A", "C") and requires_spdx(entry.path):
            blob = run_git(repo, ["show", f"{head}:{entry.path}"], binary=True)
            if b"\x00" in blob[:8192]:
                continue
            checked_added += 1
            lines = blob.decode("utf-8", errors="replace").splitlines()
            is_xml = PurePosixPath(entry.path).suffix.lower() == ".xml"
            err = check_spdx_lines(entry.path, entry.path, lines, is_xml=is_xml)
            if err:
                errors.append(err)

        if (
            code in ("A", "M", "R", "C")
            and entry.path.startswith("gpu/patches/")
            and entry.path.endswith(".patch")
        ):
            # Pure rename (R100) does not change the patch content at all.
            if entry.status == "R100":
                continue

            blob = run_git(repo, ["show", f"{head}:{entry.path}"], binary=True)
            patch_text = blob.decode("utf-8", errors="replace")
            checked_patches += 1

            base_inner: dict[str, list[str]] = {}
            if code in ("M", "R"):
                if merge_base is None:
                    merge_base = run_git(repo, ["merge-base", base, head]).strip()
                base_patch_path = entry.old_path or entry.path
                base_blob = run_git(
                    repo, ["show", f"{merge_base}:{base_patch_path}"], binary=True
                )
                base_text = base_blob.decode("utf-8", errors="replace")
                base_inner = dict(parse_patch_new_files(base_text))

            for inner_path, added_lines in parse_patch_new_files(patch_text):
                if not is_inner_patch_source(inner_path):
                    continue
                # Skip untouched legacy inner new files on modified/renamed patches.
                if inner_path in base_inner and base_inner[inner_path] == added_lines:
                    continue
                err = check_spdx_lines(
                    f"{entry.path} (new file {inner_path})",
                    entry.path,
                    added_lines,
                    is_xml=False,
                )
                if err:
                    errors.append(err)

    return checked_added, checked_patches, errors


def check_gpu_patches_tree(patches_dir: Path) -> tuple[int, int, list[str]]:
    if not patches_dir.is_dir():
        return 0, 0, [f"{patches_dir}: directory does not exist"]

    errors: list[str] = []
    series_count = 0
    total_patches = 0

    for sub in sorted(p for p in patches_dir.iterdir() if p.is_dir()):
        series_file = sub / "series"
        patch_files = sorted(sub.glob("*.patch"))
        has_series = series_file.exists() or series_file.is_symlink()
        if not patch_files and not has_series:
            continue

        series_count += 1
        total_patches += len(patch_files)
        rel_series = f"gpu/patches/{sub.name}"
        legacy_reported: set[str] = set()
        symlink_reported: set[str] = set()

        if not has_series:
            errors.append(
                f"{rel_series}/: missing series manifest "
                "(run scripts/gpu-sources.sh save to generate unnumbered patches and series)"
            )
        elif series_file.is_symlink() or not series_file.is_file():
            errors.append(f"{rel_series}/series: must be a regular file")
        else:
            seen: set[str] = set()
            seen_lower: dict[str, str] = {}
            listed: list[str] = []
            series_parse_error = False
            try:
                raw_text = series_file.read_bytes().decode("utf-8")
            except UnicodeDecodeError as exc:
                errors.append(f"{rel_series}/series: invalid UTF-8 ({exc})")
                raw_text = None
                series_parse_error = True

            if raw_text is not None:
                for lineno, raw_line in enumerate(raw_text.split("\n"), start=1):
                    if raw_line.endswith("\r"):
                        raw_line = raw_line[:-1]
                    if "\r" in raw_line:
                        errors.append(
                            f"{rel_series}/series:{lineno}: invalid line {raw_line!r} "
                            "(contains bare carriage return)"
                        )
                        series_parse_error = True
                        continue
                    entry = raw_line.strip(" \t")
                    if not entry or entry.startswith("#"):
                        continue
                    if "/" in entry or "\\" in entry:
                        errors.append(
                            f"{rel_series}/series:{lineno}: invalid patch entry '{entry}' "
                            f"(must be a plain filename in {rel_series}/ without path separators)"
                        )
                        series_parse_error = True
                        continue
                    if (
                        entry.startswith(".")
                        or entry.startswith("-")
                        or any(ch.isspace() or ord(ch) < 32 for ch in entry)
                        or not entry.endswith(".patch")
                        or entry == ".patch"
                    ):
                        errors.append(
                            f"{rel_series}/series:{lineno}: invalid patch entry '{entry}' "
                            "(expected unnumbered <slug>.patch filename)"
                        )
                        series_parse_error = True
                        continue
                    if LEGACY_PATCH_PREFIX_RE.match(entry):
                        errors.append(
                            f"{rel_series}/series:{lineno}: legacy numbered patch filename '{entry}' "
                            "is not allowed (run scripts/gpu-sources.sh save for unnumbered filenames + series)"
                        )
                        legacy_reported.add(entry)
                    if entry in seen:
                        errors.append(
                            f"{rel_series}/series:{lineno}: duplicate entry '{entry}' "
                            "(run scripts/gpu-sources.sh save)"
                        )
                        continue
                    lower = entry.lower()
                    if lower in seen_lower:
                        errors.append(
                            f"{rel_series}/series:{lineno}: case-colliding entry '{entry}' "
                            f"conflicts with '{seen_lower[lower]}' on case-insensitive filesystems "
                            "(run scripts/gpu-sources.sh save)"
                        )
                        seen.add(entry)
                        continue
                    seen.add(entry)
                    seen_lower[lower] = entry
                    listed.append(entry)
                    target = sub / entry
                    if target.is_symlink():
                        errors.append(
                            f"{rel_series}/series:{lineno}: patch '{entry}' must not be a symlink"
                        )
                        symlink_reported.add(entry)
                    elif not target.is_file():
                        errors.append(
                            f"{rel_series}/series:{lineno}: listed patch '{entry}' does not exist on disk"
                        )

                if not listed and not patch_files and not series_parse_error:
                    errors.append(
                        f"{rel_series}/series: empty series manifest "
                        "(remove series or run scripts/gpu-sources.sh save)"
                    )

                for pf in patch_files:
                    if pf.name not in seen:
                        errors.append(
                            f"{rel_series}/{pf.name}: orphan .patch file not listed in "
                            f"{rel_series}/series (add to series or run scripts/gpu-sources.sh save)"
                        )

        for pf in patch_files:
            rel_patch = f"{rel_series}/{pf.name}"
            if pf.is_symlink():
                if pf.name not in symlink_reported:
                    errors.append(f"{rel_patch}: must not be a symlink")
                continue
            if not pf.is_file():
                errors.append(f"{rel_patch}: must be a regular file")
                continue

            if LEGACY_PATCH_PREFIX_RE.match(pf.name) and pf.name not in legacy_reported:
                errors.append(
                    f"{rel_patch}: legacy numbered patch filename is not allowed "
                    "(run scripts/gpu-sources.sh save for unnumbered filenames + series)"
                )

            text = pf.read_text(encoding="utf-8", errors="replace")
            header, _ = split_patch_header_and_diff(text)
            trailer_lines = extract_patch_trailer_lines(header)
            us_matches = [
                m.group(1)
                for line in trailer_lines
                for m in (UPSTREAM_STATUS_LINE_RE.match(line),)
                if m
            ]
            if not us_matches:
                errors.append(
                    f"{rel_patch}: missing Upstream-Status: trailer "
                    "(expected Pending, Submitted <url>, or Inappropriate [why])"
                )
            else:
                for raw_val in us_matches:
                    val = raw_val.strip()
                    if not UPSTREAM_STATUS_VAL_RE.match(val):
                        errors.append(
                            f"{rel_patch}: invalid Upstream-Status '{val}' "
                            "(expected Pending, Submitted <url>, or Inappropriate [why])"
                        )

    return series_count, total_patches, errors


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--repo",
        type=Path,
        default=Path(__file__).resolve().parents[1],
        help="path to git repository root (default: repo containing this script)",
    )
    range_group = parser.add_mutually_exclusive_group()
    range_group.add_argument(
        "--base",
        help="base commit/ref for PR commit and diff checks (e.g. origin/main or HEAD^1)",
    )
    range_group.add_argument(
        "--range",
        dest="commit_range",
        metavar="BASE..HEAD",
        help="shorthand for --base BASE --head HEAD",
    )
    parser.add_argument(
        "--head",
        default="HEAD",
        help="head commit/ref for PR commit and diff checks (default: HEAD)",
    )
    parser.add_argument(
        "--patches-dir",
        type=Path,
        default=None,
        help="override gpu/patches directory path (default: <repo>/gpu/patches)",
    )
    parser.add_argument(
        "--patches-only",
        action="store_true",
        help="only run gpu/patches/ series manifest and Upstream-Status checks",
    )
    parser.add_argument(
        "--skip-patches",
        action="store_true",
        help="skip repo-wide gpu/patches/ tree check",
    )
    args = parser.parse_args(argv)
    if args.commit_range is not None:
        if "..." in args.commit_range or args.commit_range.count("..") != 1:
            parser.error("--range must be in BASE..HEAD form")
        base_part, head_part = args.commit_range.split("..", 1)
        if not base_part.strip() or not head_part.strip():
            parser.error("--range must specify non-empty BASE and HEAD")
        args.base, args.head = base_part, head_part
    if args.base is not None and not args.base.strip():
        parser.error("--base must be non-empty")
    if not args.head or not args.head.strip():
        parser.error("--head must be non-empty")
    if args.patches_only and args.skip_patches:
        parser.error("--patches-only and --skip-patches cannot be combined")
    if args.patches_only and args.base is not None:
        parser.error("--patches-only cannot be combined with --base/--range")
    if args.skip_patches and args.base is None:
        parser.error("--skip-patches requires --base or --range")
    return args


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    repo = args.repo.resolve()
    patches_dir = (
        args.patches_dir.resolve()
        if args.patches_dir is not None
        else repo / "gpu" / "patches"
    )

    dco_errors: list[str] = []
    spdx_errors: list[str] = []
    patch_errors: list[str] = []

    try:
        if not args.patches_only and args.base is not None:
            commit_count, dco_errors = check_dco(repo, args.base, args.head)
            if not dco_errors:
                print(f"DCO: ok ({commit_count} commit(s) in {args.base}..{args.head})")

            added_count, patched_count, spdx_errors = check_diff_spdx(
                repo, args.base, args.head
            )
            if not spdx_errors:
                print(
                    f"SPDX: ok ({added_count} added file(s), "
                    f"{patched_count} changed patch(es))"
                )

        if not args.skip_patches:
            series_count, total_patches, patch_errors = check_gpu_patches_tree(
                patches_dir
            )
            if not patch_errors:
                print(
                    f"gpu/patches: ok ({series_count} series, {total_patches} patch(es))"
                )
    except (OSError, RuntimeError) as exc:
        print(f"check-pr-hygiene: error: {exc}", file=sys.stderr)
        return 2

    all_errors = dco_errors + spdx_errors + patch_errors
    if not all_errors:
        return 0

    if dco_errors:
        print("DCO sign-off failures:", file=sys.stderr)
        for err in dco_errors:
            print(f"  - {err}", file=sys.stderr)
        print(
            "  Fix: run `git rebase --signoff origin/main` "
            "(or `git commit --amend -s` for a single commit).",
            file=sys.stderr,
        )
    if spdx_errors:
        print("SPDX header failures:", file=sys.stderr)
        for err in spdx_errors:
            print(f"  - {err}", file=sys.stderr)
    if patch_errors:
        print("gpu/patches/ failures:", file=sys.stderr)
        for err in patch_errors:
            print(f"  - {err}", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
