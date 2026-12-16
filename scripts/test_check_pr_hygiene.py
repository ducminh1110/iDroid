# SPDX-License-Identifier: GPL-3.0-or-later

from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


CHECKER = Path(__file__).resolve().parent / "check-pr-hygiene.py"


def make_patch(
    subject: str,
    *,
    upstream_status: str | None = "Pending",
    diff_body: str = (
        "diff --git a/src/existing.c b/src/existing.c\n"
        "index 1111111..2222222 100644\n"
        "--- a/src/existing.c\n"
        "+++ b/src/existing.c\n"
        "@@ -1 +1,2 @@\n"
        " int x;\n"
        "+int y;\n"
    ),
) -> str:
    lines = [
        "From 0000000000000000000000000000000000000000 Mon Sep 17 00:00:00 2001",
        "From: Test Author <test@example.com>",
        "Date: Mon, 14 Dec 2026 00:00:00 +0000",
        f"Subject: [PATCH] {subject}",
        "",
        "Patch description.",
        "",
    ]
    if upstream_status is not None:
        lines.append(f"Upstream-Status: {upstream_status}")
    lines.append("Signed-off-by: Test Author <test@example.com>")
    lines.append("---")
    lines.append(diff_body.rstrip("\n"))
    lines.append("")
    return "\n".join(lines)


class PrHygieneTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.repo = Path(tmp.name) / "repo"
        self.repo.mkdir()
        self.git("init", "-q", "-b", "main")
        self.git("config", "user.name", "Test Author")
        self.git("config", "user.email", "test@example.com")
        self.write(
            "kernel/legacy.cpp",
            "// legacy file without spdx\nint legacy() { return 0; }\n",
        )
        self.write(
            "gpu/patches/reims-vgpu/legacy.patch",
            make_patch(
                "legacy patch",
                diff_body=(
                    "diff --git a/src/old_new.rs b/src/old_new.rs\n"
                    "new file mode 100644\n"
                    "index 0000000..1111111\n"
                    "--- /dev/null\n"
                    "+++ b/src/old_new.rs\n"
                    "@@ -0,0 +1 @@\n"
                    "+// legacy inner file without spdx\n"
                ),
            ),
        )
        self.write("gpu/patches/reims-vgpu/series", "legacy.patch\n")
        self.write("gpu/patches/reims-vgpu/prepare.sh", "#!/bin/bash\n")
        self.commit("initial base commit", signoff=True)
        self.base = self.git("rev-parse", "HEAD").strip()

    def git(self, *args: str) -> str:
        env = {
            **os.environ,
            "GIT_CONFIG_GLOBAL": "/dev/null",
            "GIT_CONFIG_NOSYSTEM": "1",
        }
        proc = subprocess.run(
            ["git", "-C", str(self.repo), *args],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
        )
        if proc.returncode != 0:
            raise AssertionError(f"git {args} failed: {proc.stderr}")
        return proc.stdout

    def write(self, rel_path: str, content: str) -> None:
        path = self.repo / rel_path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")

    def commit(self, message: str, *, signoff: bool = True) -> str:
        self.git("add", "-A")
        cmd = ["commit", "-q", "--allow-empty", "-m", message]
        if signoff:
            cmd.append("-s")
        self.git(*cmd)
        return self.git("rev-parse", "HEAD").strip()

    def run_checker(self, *args: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, str(CHECKER), "--repo", str(self.repo), *args],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )

    def assert_ok(self, *args: str) -> str:
        res = self.run_checker(*args)
        self.assertEqual(res.returncode, 0, res.stdout)
        return res.stdout

    def assert_fails(self, *args: str, contains: str) -> str:
        res = self.run_checker(*args)
        self.assertNotEqual(res.returncode, 0, res.stdout)
        self.assertIn(contains, res.stdout)
        return res.stdout

    # --- DCO tests ---

    def test_dco_valid_single_and_multi_commit(self):
        self.write("kernel/a.cpp", "// SPDX-License-Identifier: GPL-3.0-or-later\nint a;\n")
        self.commit("add a", signoff=True)
        self.write("kernel/b.cpp", "// SPDX-License-Identifier: GPL-3.0-or-later\nint b;\n")
        self.commit("add b", signoff=True)
        out = self.assert_ok("--base", self.base, "--head", "HEAD")
        self.assertIn("DCO: ok (2 commit(s)", out)

    def test_dco_missing_signoff_fails_with_hint(self):
        self.write("kernel/a.cpp", "// SPDX-License-Identifier: GPL-3.0-or-later\nint a;\n")
        bad = self.commit("unsigned commit", signoff=False)
        out = self.assert_fails("--base", self.base, contains=bad[:12])
        self.assertIn("git rebase --signoff", out)

    def test_dco_rejects_malformed_and_body_quoted_signoff(self):
        cases = [
            "bad email\n\nSigned-off-by: Alice <not-an-email>",
            "missing name\n\nSigned-off-by: <alice@example.com>",
            "localhost email\n\nSigned-off-by: Alice <alice@localhost>",
            (
                "quoted in body only\n\n"
                "Example line:\n"
                "Signed-off-by: Alice <alice@example.com>\n\n"
                "This trailing paragraph means the line above is body prose, not a trailer."
            ),
        ]
        for idx, msg in enumerate(cases):
            with self.subTest(idx=idx):
                self.git("checkout", "-q", "-B", f"dco-bad-{idx}", self.base)
                self.commit(msg, signoff=False)
                self.assert_fails("--base", self.base, contains="missing valid Signed-off-by")

    def test_dco_checks_merge_commits_in_range(self):
        self.git("checkout", "-q", "-b", "side", self.base)
        self.write("kernel/side.cpp", "// SPDX-License-Identifier: GPL-3.0-or-later\nint s;\n")
        self.commit("side commit", signoff=True)

        self.git("checkout", "-q", "main")
        self.write("kernel/main_new.cpp", "// SPDX-License-Identifier: GPL-3.0-or-later\nint m;\n")
        self.commit("main commit", signoff=True)

        # Unsigned merge commit inside range MUST fail.
        self.git("merge", "--no-ff", "-m", "Merge branch 'side'", "side")
        self.assert_fails("--base", self.base, contains="Merge branch 'side'")

        # Signed merge commit passes.
        self.git("commit", "--amend", "-s", "--no-edit")
        self.assert_ok("--base", self.base, "--head", "HEAD")

    def test_github_pr_synthetic_merge_head_pattern(self):
        # Simulate main advancing after PR branched, and GitHub creating an unsigned merge commit.
        self.git("checkout", "-q", "-b", "pr-branch", self.base)
        self.write("kernel/pr.cpp", "// SPDX-License-Identifier: GPL-3.0-or-later\nint p;\n")
        self.commit("pr commit", signoff=True)

        self.git("checkout", "-q", "main")
        self.write("kernel/other_on_main.cpp", "// no spdx on base branch\nint x;\n")
        self.commit("main moved without spdx", signoff=False)

        # Unsigned synthetic GitHub merge commit (HEAD^1 = main, HEAD^2 = pr-branch).
        self.git("merge", "--no-ff", "-m", "Merge pr-branch into main", "pr-branch")
        self.assert_ok("--base", "HEAD^1", "--head", "HEAD^2")

    # --- SPDX tests ---

    def test_spdx_valid_positions_and_zones(self):
        self.write("kernel/new.cpp", "// SPDX-License-Identifier: GPL-3.0-or-later\nint x;\n")
        self.write("tests/guest/shader.metal", "// SPDX-License-Identifier: GPL-3.0-or-later\nkernel void k() {}\n")
        self.write("gpu/host/fns.inc", "// SPDX-License-Identifier: GPL-3.0-or-later\nFN(Foo)\n")
        self.write("scripts/tool.sh", "#!/bin/sh\n# SPDX-License-Identifier: GPL-3.0-or-later\necho hi\n")
        self.write("scripts/tool.py", "#!/usr/bin/env python3\n# SPDX-License-Identifier: GPL-3.0-or-later\n")
        self.write(
            "app/res/values-es/feature.xml",
            '<!-- SPDX-License-Identifier: GPL-3.0-or-later -->\n<resources/>\n',
        )
        self.write(
            "app/res/values-fr/feature.xml",
            '<?xml version="1.0" encoding="utf-8"?>\n'
            '<!-- SPDX-License-Identifier: GPL-3.0-or-later -->\n'
            '<resources/>\n',
        )
        self.write(
            "gpu/bundle/compat/new_stub.h",
            "// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later\n",
        )
        self.write(
            "gpu/patches/reims-vgpu/helper.py",
            "#!/usr/bin/env python3\n# SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later\n",
        )
        self.write("tools/fwprep/aea/extra.go", "// SPDX-License-Identifier: MIT\npackage aea\n")
        # Non-enforced and skipped paths:
        self.write("docs/notes.md", "# Notes without SPDX\n")
        self.write("kernel/gen/generated.c", "/* generated table */\n")
        self.write("kernel/gen/generated_names.inc", "/* generated inc table */\n")
        self.write("site/page.xml", "<urlset/>\n")
        self.write("site/app.js", "console.log(1);\n")
        self.write("tests/abi/expected/foo.txt", "ok\n")
        self.write("tools/fwprep/gen_string.go", "// Code generated by stringer; DO NOT EDIT.\npackage x\n")
        self.write("scripts/__init__.py", "")
        # Modifying legacy file without SPDX must not fail:
        self.write("kernel/legacy.cpp", "// legacy file without spdx\nint legacy() { return 1; }\n")
        self.commit("add compliant files and skipped files", signoff=True)
        self.assert_ok("--base", self.base)

    def test_spdx_missing_wrong_zone_and_misplaced(self):
        cases = [
            ("kernel/missing.cpp", "int x;\n", "missing SPDX-License-Identifier: GPL-3.0-or-later"),
            (
                "tests/guest/missing.metal",
                "kernel void k() {}\n",
                "missing SPDX-License-Identifier: GPL-3.0-or-later",
            ),
            (
                "gpu/host/missing.inc",
                "FN(Foo)\n",
                "missing SPDX-License-Identifier: GPL-3.0-or-later",
            ),
            (
                "app/res/values-es/no_spdx.xml",
                '<?xml version="1.0" encoding="utf-8"?>\n<resources/>\n',
                "missing SPDX-License-Identifier: GPL-3.0-or-later",
            ),
            (
                "kernel/typo.c",
                "// SPDX-License-Identifier: GPL-3.0-or-late\nint x;\n",
                "wrong SPDX-License-Identifier 'GPL-3.0-or-late'",
            ),
            (
                "kernel/wrong_mit.cpp",
                "// SPDX-License-Identifier: MIT\nint x;\n",
                "expected GPL-3.0-or-later",
            ),
            (
                "gpu/bundle/compat/wrong.h",
                "// SPDX-License-Identifier: GPL-3.0-or-later\n",
                "expected GPL-2.0-or-later OR LGPL-3.0-or-later",
            ),
            (
                "gpu/patches/mesa/wrong_dual.sh",
                "#!/bin/sh\n# SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later\n",
                "expected MIT",
            ),
            (
                "tools/fwprep/aea/wrong.go",
                "// SPDX-License-Identifier: GPL-3.0-or-later\npackage aea\n",
                "expected MIT",
            ),
            (
                "scripts/late.py",
                "#!/usr/bin/env python3\n\n# SPDX-License-Identifier: GPL-3.0-or-later\n",
                "must be on line 1 (or line 2 after #!)",
            ),
        ]
        for idx, (path, content, expected_err) in enumerate(cases):
            with self.subTest(path=path):
                self.git("checkout", "-q", "-B", f"spdx-bad-{idx}", self.base)
                self.write(path, content)
                self.commit(f"bad spdx {path}", signoff=True)
                self.assert_fails("--base", self.base, contains=expected_err)

    def test_spdx_renamed_legacy_file_not_flagged(self):
        self.git("mv", "kernel/legacy.cpp", "kernel/legacy_renamed.cpp")
        self.commit("rename legacy file", signoff=True)
        self.assert_ok("--base", self.base)

    # --- Inner patch new-file SPDX tests ---

    def test_inner_patch_new_file_spdx(self):
        good_diff = (
            "diff --git a/guest/bundle/src/NewFile.mm b/guest/bundle/src/NewFile.mm\n"
            "new file mode 100644\n"
            "index 0000000..1111111\n"
            "--- /dev/null\n"
            "+++ b/guest/bundle/src/NewFile.mm\n"
            "@@ -0,0 +1,2 @@\n"
            "+// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later\n"
            "+int ok = 1;\n"
        )
        self.write(
            "gpu/patches/reims-vgpu/add-good.patch",
            make_patch("add good file", diff_body=good_diff),
        )
        self.write("gpu/patches/reims-vgpu/series", "legacy.patch\nadd-good.patch\n")
        mesa_diff = (
            "diff --git a/src/util/new_helper.c b/src/util/new_helper.c\n"
            "new file mode 100644\n"
            "index 0000000..1111111\n"
            "--- /dev/null\n"
            "+++ b/src/util/new_helper.c\n"
            "@@ -0,0 +1,2 @@\n"
            "+/* SPDX-License-Identifier: MIT */\n"
            "+int ok = 1;\n"
        )
        self.write(
            "gpu/patches/mesa/add-mesa-helper.patch",
            make_patch("add mesa helper", diff_body=mesa_diff),
        )
        self.write("gpu/patches/mesa/series", "add-mesa-helper.patch\n")
        self.commit("add compliant patches", signoff=True)
        self.assert_ok("--base", self.base)

    def test_inner_patch_missing_spdx_fails(self):
        bad_diff = (
            "diff --git a/crates/metal2vulkan-runtime/src/leak.rs b/crates/metal2vulkan-runtime/src/leak.rs\n"
            "new file mode 100644\n"
            "index 0000000..1111111\n"
            "--- /dev/null\n"
            "+++ b/crates/metal2vulkan-runtime/src/leak.rs\n"
            "@@ -0,0 +1,2 @@\n"
            "+//! forgot spdx header\n"
            "+pub fn leak() {}\n"
        )
        self.write(
            "gpu/patches/metal2vulkan/leak.patch",
            make_patch("leak without spdx", diff_body=bad_diff),
        )
        self.write("gpu/patches/metal2vulkan/series", "leak.patch\n")
        self.commit("add patch with inner leak", signoff=True)
        out = self.assert_fails(
            "--base",
            self.base,
            contains="gpu/patches/metal2vulkan/leak.patch (new file crates/metal2vulkan-runtime/src/leak.rs)",
        )
        self.assertIn("missing SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later", out)

    def test_inner_patch_wrong_license_fails(self):
        wrong_diff = (
            "diff --git a/guest/bundle/src/Wrong.mm b/guest/bundle/src/Wrong.mm\n"
            "new file mode 100644\n"
            "index 0000000..1111111\n"
            "--- /dev/null\n"
            "+++ b/guest/bundle/src/Wrong.mm\n"
            "@@ -0,0 +1,2 @@\n"
            "+// SPDX-License-Identifier: GPL-3.0-or-later\n"
            "+int bad = 1;\n"
        )
        self.write(
            "gpu/patches/reims-vgpu/wrong-lic.patch",
            make_patch("wrong license", diff_body=wrong_diff),
        )
        self.write("gpu/patches/reims-vgpu/series", "legacy.patch\nwrong-lic.patch\n")
        self.commit("wrong license in patch", signoff=True)
        self.assert_fails(
            "--base",
            self.base,
            contains="wrong SPDX-License-Identifier 'GPL-3.0-or-later'",
        )

    def test_inner_patch_mesa_rejects_dual_license(self):
        wrong_mesa_diff = (
            "diff --git a/src/util/bad_helper.c b/src/util/bad_helper.c\n"
            "new file mode 100644\n"
            "index 0000000..1111111\n"
            "--- /dev/null\n"
            "+++ b/src/util/bad_helper.c\n"
            "@@ -0,0 +1,2 @@\n"
            "+/* SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later */\n"
            "+int bad = 1;\n"
        )
        self.write(
            "gpu/patches/mesa/bad-mesa-license.patch",
            make_patch("bad mesa license", diff_body=wrong_mesa_diff),
        )
        self.write("gpu/patches/mesa/series", "bad-mesa-license.patch\n")
        self.commit("wrong dual license in mesa patch", signoff=True)
        out = self.assert_fails(
            "--base",
            self.base,
            contains="wrong SPDX-License-Identifier 'GPL-2.0-or-later OR LGPL-3.0-or-later'",
        )
        self.assertIn("expected MIT", out)

    # --- gpu/patches/ series manifest & Upstream-Status tests ---

    def test_gpu_patches_valid_series_with_comments_and_blanks(self):
        self.write("gpu/patches/reims-vgpu/second.patch", make_patch("second"))
        self.write(
            "gpu/patches/reims-vgpu/series",
            "# Ordered patch series\n\nlegacy.patch\n  # indented comment\nsecond.patch\n\n",
        )
        out = self.assert_ok("--patches-only")
        self.assertIn("gpu/patches: ok (1 series, 2 patch(es))", out)

    def test_gpu_patches_missing_series_fails(self):
        (self.repo / "gpu/patches/reims-vgpu/series").unlink()
        out = self.assert_fails("--patches-only", contains="missing series manifest")
        self.assertIn("scripts/gpu-sources.sh save", out)

    def test_gpu_patches_missing_listed_patch_fails(self):
        self.write(
            "gpu/patches/reims-vgpu/series",
            "legacy.patch\ndoes-not-exist.patch\n",
        )
        self.assert_fails(
            "--patches-only",
            contains="listed patch 'does-not-exist.patch' does not exist on disk",
        )

        # Even when a series directory has ONLY a series file and zero .patch files on disk.
        self.write("gpu/patches/mesa/series", "ghost.patch\n")
        self.assert_fails(
            "--patches-only",
            contains="gpu/patches/mesa/series:1: listed patch 'ghost.patch' does not exist on disk",
        )

    def test_gpu_patches_orphan_patch_fails(self):
        self.write("gpu/patches/reims-vgpu/orphan.patch", make_patch("orphan"))
        out = self.assert_fails(
            "--patches-only",
            contains="gpu/patches/reims-vgpu/orphan.patch: orphan .patch file not listed in gpu/patches/reims-vgpu/series",
        )
        self.assertIn("scripts/gpu-sources.sh save", out)

    def test_gpu_patches_duplicate_series_entry_fails(self):
        self.write(
            "gpu/patches/reims-vgpu/series",
            "legacy.patch\nlegacy.patch\n",
        )
        self.assert_fails(
            "--patches-only",
            contains="gpu/patches/reims-vgpu/series:2: duplicate entry 'legacy.patch'",
        )

    def test_gpu_patches_invalid_series_entries_fail(self):
        bad_entries = [
            ("../escape.patch", "without path separators"),
            ("sub/nested.patch", "without path separators"),
            ("sub\\nested.patch", "without path separators"),
            ("not-a-patch.txt", "expected unnumbered <slug>.patch"),
            (".patch", "expected unnumbered <slug>.patch"),
            (".hidden.patch", "expected unnumbered <slug>.patch"),
            ("-leading-dash.patch", "expected unnumbered <slug>.patch"),
            ("legacy.patch -p1", "expected unnumbered <slug>.patch"),
            ("legacy.patch\u00a0", "expected unnumbered <slug>.patch"),
            ("a.patch\x0bb.patch", "expected unnumbered <slug>.patch"),
            ("a.patch\x0cb.patch", "expected unnumbered <slug>.patch"),
            ("a.patch\u2028b.patch", "expected unnumbered <slug>.patch"),
        ]
        for entry, expected_err in bad_entries:
            with self.subTest(entry=entry):
                self.write(
                    "gpu/patches/reims-vgpu/series",
                    f"legacy.patch\n{entry}\n",
                )
                self.assert_fails("--patches-only", contains=expected_err)

    def test_gpu_patches_series_bare_cr_case_collision_and_bad_utf8_fail(self):
        # Bare CR must fail (not silently split as line separator).
        self.write("gpu/patches/reims-vgpu/second.patch", make_patch("second"))
        (self.repo / "gpu/patches/reims-vgpu/series").write_bytes(
            b"legacy.patch\rsecond.patch\n"
        )
        self.assert_fails("--patches-only", contains="contains bare carriage return")

        # Bare CR inside comment line must also fail.
        (self.repo / "gpu/patches/reims-vgpu/series").write_bytes(
            b"# comment\rlegacy.patch\nsecond.patch\n"
        )
        self.assert_fails("--patches-only", contains="contains bare carriage return")

        # Case-colliding entries must fail (cross-OS macOS/Linux safety).
        (self.repo / "gpu/patches/reims-vgpu/series").write_bytes(
            b"legacy.patch\nLegacy.patch\nsecond.patch\n"
        )
        self.assert_fails("--patches-only", contains="case-colliding entry 'Legacy.patch'")

        # Invalid UTF-8 bytes must fail cleanly.
        (self.repo / "gpu/patches/reims-vgpu/series").write_bytes(b"\xff\xfe.patch\n")
        self.assert_fails("--patches-only", contains="invalid UTF-8")

        # Valid CRLF still accepted cleanly.
        (self.repo / "gpu/patches/reims-vgpu/series").write_bytes(
            b"legacy.patch\r\nsecond.patch\r\n"
        )
        self.assert_ok("--patches-only")

    def test_gpu_patches_legacy_numbered_prefix_rejected(self):
        self.write("gpu/patches/reims-vgpu/0001-legacy.patch", make_patch("legacy numbered"))
        self.write(
            "gpu/patches/reims-vgpu/series",
            "legacy.patch\n0001-legacy.patch\n",
        )
        out = self.assert_fails(
            "--patches-only",
            contains="legacy numbered patch filename '0001-legacy.patch' is not allowed",
        )
        self.assertIn("scripts/gpu-sources.sh save", out)

        # Also rejected when sitting on disk without being in series.
        self.write("gpu/patches/reims-vgpu/series", "legacy.patch\n")
        out = self.assert_fails(
            "--patches-only",
            contains="gpu/patches/reims-vgpu/0001-legacy.patch: legacy numbered patch filename is not allowed",
        )
        self.assertIn("orphan .patch file", out)

    def test_gpu_patches_empty_series_fails(self):
        self.write("gpu/patches/mesa/series", "# only a comment\n\n")
        self.assert_fails("--patches-only", contains="empty series manifest")

    def test_gpu_patches_symlink_rejected(self):
        (self.repo / "gpu/patches/reims-vgpu/link.patch").symlink_to("legacy.patch")
        self.write("gpu/patches/reims-vgpu/series", "legacy.patch\nlink.patch\n")
        self.assert_fails("--patches-only", contains="must not be a symlink")

    def test_gpu_patches_missing_or_invalid_upstream_status_fails(self):
        self.write(
            "gpu/patches/reims-vgpu/no-us.patch",
            make_patch("no upstream status", upstream_status=None),
        )
        self.write("gpu/patches/reims-vgpu/series", "legacy.patch\nno-us.patch\n")
        self.assert_fails("--patches-only", contains="missing Upstream-Status: trailer")

        invalid_values = [
            "",
            "Maybe",
            "Pending extra",
            "Submitted",
            "Submitted not-a-url",
            "Submitted https://",
            "Submitted https://example.com/pr/1 extra",
            "Inappropriate",
            "Inappropriate []",
            "Inappropriate [   ]",
            "Inappropriate no-brackets",
            "Inappropriate [why] extra",
            "Accepted",
            "Denied",
            "Backport",
        ]
        for bad_val in invalid_values:
            with self.subTest(upstream_status=bad_val):
                self.write(
                    "gpu/patches/reims-vgpu/no-us.patch",
                    make_patch("bad upstream status", upstream_status=bad_val),
                )
                self.assert_fails(
                    "--patches-only",
                    contains=f"invalid Upstream-Status '{bad_val}'",
                )

        # Upstream-Status only inside diff body (after ---) must not count.
        self.write(
            "gpu/patches/reims-vgpu/no-us.patch",
            make_patch(
                "in diff only",
                upstream_status=None,
                diff_body=(
                    "diff --git a/a.txt b/a.txt\n"
                    "--- a/a.txt\n"
                    "+++ b/a.txt\n"
                    "@@ -1 +1,2 @@\n"
                    " x\n"
                    "+Upstream-Status: Pending\n"
                ),
            ),
        )
        self.assert_fails("--patches-only", contains="missing Upstream-Status: trailer")

        # Body-only Upstream-Status lines before prose must not count as a trailer.
        body_only_cases = [
            (
                "From 0000000000000000000000000000000000000000 Mon Sep 17 00:00:00 2001\n"
                "From: Test Author <test@example.com>\n"
                "Date: Mon, 14 Dec 2026 00:00:00 +0000\n"
                "Subject: [PATCH] body only before trailing prose\n"
                "\n"
                "Upstream-Status: Pending\n"
                "\n"
                "Trailing prose paragraph means the line above is not in the trailer block.\n"
                "---\n"
                "diff --git a/a.txt b/a.txt\n"
                "--- a/a.txt\n"
                "+++ a/a.txt\n"
                "@@ -1 +1,2 @@\n"
                " x\n"
                "+y\n"
            ),
            (
                "From 0000000000000000000000000000000000000000 Mon Sep 17 00:00:00 2001\n"
                "From: Test Author <test@example.com>\n"
                "Date: Mon, 14 Dec 2026 00:00:00 +0000\n"
                "Subject: [PATCH] body only before prose and signoff\n"
                "\n"
                "Upstream-Status: Pending\n"
                "\n"
                "More explanation in the body.\n"
                "\n"
                "Signed-off-by: Test Author <test@example.com>\n"
                "---\n"
                "diff --git a/a.txt b/a.txt\n"
                "--- a/a.txt\n"
                "+++ a/a.txt\n"
                "@@ -1 +1,2 @@\n"
                " x\n"
                "+y\n"
            ),
            (
                "From 0000000000000000000000000000000000000000 Mon Sep 17 00:00:00 2001\n"
                "From: Test Author <test@example.com>\n"
                "Date: Mon, 14 Dec 2026 00:00:00 +0000\n"
                "Subject: [PATCH] example block before signoff\n"
                "\n"
                "Example:\n"
                "Upstream-Status: Pending\n"
                "\n"
                "Signed-off-by: Test Author <test@example.com>\n"
                "---\n"
                "diff --git a/a.txt b/a.txt\n"
                "--- a/a.txt\n"
                "+++ a/a.txt\n"
                "@@ -1 +1,2 @@\n"
                " x\n"
                "+y\n"
            ),
            (
                "From 0000000000000000000000000000000000000000 Mon Sep 17 00:00:00 2001\n"
                "From: Test Author <test@example.com>\n"
                "Date: Mon, 14 Dec 2026 00:00:00 +0000\n"
                "Subject: [PATCH] non-trailer line between status and signoff\n"
                "\n"
                "Upstream-Status: Pending\n"
                "Some prose breaking the trailer block.\n"
                "Signed-off-by: Test Author <test@example.com>\n"
                "---\n"
                "diff --git a/a.txt b/a.txt\n"
                "--- a/a.txt\n"
                "+++ a/a.txt\n"
                "@@ -1 +1,2 @@\n"
                " x\n"
                "+y\n"
            ),
        ]
        for idx, patch_text in enumerate(body_only_cases):
            with self.subTest(body_case=idx):
                self.write("gpu/patches/reims-vgpu/no-us.patch", patch_text)
                self.assert_fails("--patches-only", contains="missing Upstream-Status: trailer")

    def test_gpu_patches_valid_upstream_statuses(self):
        self.write(
            "gpu/patches/metal2vulkan/pending.patch",
            make_patch("pending", upstream_status="Pending"),
        )
        self.write(
            "gpu/patches/metal2vulkan/submitted.patch",
            make_patch("submitted", upstream_status="Submitted https://example.com/pr/1"),
        )
        self.write(
            "gpu/patches/metal2vulkan/inappropriate.patch",
            make_patch("inappropriate", upstream_status="Inappropriate [iDroid specific]"),
        )
        # Multi-group trailer paragraphs (blank lines between trailer groups) and attribution line.
        self.write(
            "gpu/patches/metal2vulkan/split-trailers.patch",
            (
                "From 0000000000000000000000000000000000000000 Mon Sep 17 00:00:00 2001\n"
                "From: Test Author <test@example.com>\n"
                "Date: Mon, 14 Dec 2026 00:00:00 +0000\n"
                "Subject: [PATCH] split trailer groups\n"
                "\n"
                "Upstream-Status: Pending\n"
                "\n"
                "Signed-off-by: Test Author <test@example.com>\n"
                "\n"
                "Co-authored-by: Helper <helper@example.com>\n"
                "---\n"
                "diff --git a/a.txt b/a.txt\n"
                "--- a/a.txt\n"
                "+++ a/a.txt\n"
                "@@ -1 +1,2 @@\n"
                " x\n"
                "+y\n"
            ),
        )
        self.write(
            "gpu/patches/metal2vulkan/attribution-before-trailers.patch",
            (
                "From 0000000000000000000000000000000000000000 Mon Sep 17 00:00:00 2001\n"
                "From: Test Author <test@example.com>\n"
                "Date: Mon, 14 Dec 2026 00:00:00 +0000\n"
                "Subject: [PATCH] attribution line before trailers\n"
                "\n"
                "Body description.\n"
                "\n"
                "Based on upstream discussion.\n"
                "Upstream-Status: Pending\n"
                "Signed-off-by: Test Author <test@example.com>\n"
                "---\n"
                "diff --git a/a.txt b/a.txt\n"
                "--- a/a.txt\n"
                "+++ a/a.txt\n"
                "@@ -1 +1,2 @@\n"
                " x\n"
                "+y\n"
            ),
        )
        self.write(
            "gpu/patches/metal2vulkan/series",
            (
                "pending.patch\n"
                "submitted.patch\n"
                "inappropriate.patch\n"
                "split-trailers.patch\n"
                "attribution-before-trailers.patch\n"
            ),
        )
        out = self.assert_ok("--patches-only")
        self.assertIn("gpu/patches: ok (2 series, 6 patch(es))", out)

    # --- Regression tests for edge cases ---

    def test_migration_r100_rename_legacy_numbered_patch_passes(self):
        # Simulate pre-migration base with legacy 0004-Android-*.patch adding an inner file
        # without SPDX, then migrating via git mv (R100) + series manifest.
        self.write(
            "gpu/patches/reims-vgpu/0004-Android-the-display-s-window.patch",
            make_patch(
                "Android: the display's window",
                diff_body=(
                    "diff --git a/crates/reims-vgpu/src/android_window.rs b/crates/reims-vgpu/src/android_window.rs\n"
                    "new file mode 100644\n"
                    "index 0000000..1111111\n"
                    "--- /dev/null\n"
                    "+++ b/crates/reims-vgpu/src/android_window.rs\n"
                    "@@ -0,0 +1 @@\n"
                    "+// legacy inner file without spdx\n"
                ),
            ),
        )
        (self.repo / "gpu/patches/reims-vgpu/series").unlink()
        pre_migration = self.commit("pre-migration legacy numbered patch", signoff=True)

        self.git(
            "mv",
            "gpu/patches/reims-vgpu/0004-Android-the-display-s-window.patch",
            "gpu/patches/reims-vgpu/Android-the-display-s-window.patch",
        )
        self.write(
            "gpu/patches/reims-vgpu/series",
            "legacy.patch\nAndroid-the-display-s-window.patch\n",
        )
        self.commit("migrate legacy patch to unnumbered + series", signoff=True)
        self.assert_ok("--base", pre_migration, "--head", "HEAD")

    def test_rename_and_unrelated_edit_to_legacy_patch_do_not_false_positive(self):
        # Pure R100 rename of legacy.patch -> legacy-renamed.patch
        self.git(
            "mv",
            "gpu/patches/reims-vgpu/legacy.patch",
            "gpu/patches/reims-vgpu/legacy-renamed.patch",
        )
        self.write(
            "gpu/patches/reims-vgpu/earlier.patch",
            make_patch("earlier patch"),
        )
        self.write(
            "gpu/patches/reims-vgpu/series",
            "earlier.patch\nlegacy-renamed.patch\n",
        )
        self.commit("insert earlier patch and rename legacy", signoff=True)
        self.assert_ok("--base", self.base)

        # Unrelated modification (M) to the legacy patch leaving legacy src/old_new.rs untouched.
        extra_hunk = (
            "diff --git a/src/old_new.rs b/src/old_new.rs\n"
            "new file mode 100644\n"
            "index 0000000..1111111\n"
            "--- /dev/null\n"
            "+++ b/src/old_new.rs\n"
            "@@ -0,0 +1 @@\n"
            "+// legacy inner file without spdx\n"
            "diff --git a/src/other.rs b/src/other.rs\n"
            "index 1111111..2222222 100644\n"
            "--- a/src/other.rs\n"
            "+++ b/src/other.rs\n"
            "@@ -1 +1,2 @@\n"
            " fn a() {}\n"
            "+fn b() {}\n"
        )
        self.write(
            "gpu/patches/reims-vgpu/legacy-renamed.patch",
            make_patch("legacy patch with unrelated hunk", diff_body=extra_hunk),
        )
        self.commit("touch unrelated hunk in legacy patch", signoff=True)
        self.assert_ok("--base", self.base)

        # Adding a brand-new inner file without SPDX into that same modified patch MUST still fail.
        leak_hunk = extra_hunk + (
            "diff --git a/src/new_leak.rs b/src/new_leak.rs\n"
            "new file mode 100644\n"
            "index 0000000..3333333\n"
            "--- /dev/null\n"
            "+++ b/src/new_leak.rs\n"
            "@@ -0,0 +1 @@\n"
            "+pub fn leak() {}\n"
        )
        self.write(
            "gpu/patches/reims-vgpu/legacy-renamed.patch",
            make_patch("legacy patch adding new leak", diff_body=leak_hunk),
        )
        self.commit("add new inner file without spdx in legacy patch", signoff=True)
        self.assert_fails(
            "--base",
            self.base,
            contains="legacy-renamed.patch (new file src/new_leak.rs)",
        )

    def test_cli_rejects_empty_and_malformed_range_flags(self):
        bad_invocations = [
            ("--base", ""),
            ("--base", "   "),
            ("--base", self.base, "--head", ""),
            ("--range", "..HEAD"),
            ("--range", f"{self.base}.."),
            ("--range", f"{self.base}...HEAD"),
            ("--range", "a..b..c"),
            ("--patches-only", "--base", ""),
            ("--skip-patches",),
        ]
        for argv in bad_invocations:
            with self.subTest(argv=argv):
                res = self.run_checker(*argv)
                self.assertEqual(res.returncode, 2, f"argv={argv} output={res.stdout}")

    def test_patch_body_dashes_and_crlf(self):
        # Commit message with a '---' divider and a quoted diff --git line BEFORE Upstream-Status.
        body_with_dashes = (
            "From 0000000000000000000000000000000000000000 Mon Sep 17 00:00:00 2001\n"
            "From: Test Author <test@example.com>\n"
            "Date: Mon, 14 Dec 2026 00:00:00 +0000\n"
            "Subject: [PATCH] commit body with divider\n"
            "\n"
            "Notes before divider.\n"
            "---\n"
            "More notes after divider, mentioning:\n"
            "diff --git a/fake.rs b/fake.rs\n"
            "\n"
            "Upstream-Status: Pending\n"
            "Signed-off-by: Test Author <test@example.com>\n"
            "---\n"
            " src/real.rs | 2 ++\n"
            " 1 file changed, 2 insertions(+)\n"
            "\n"
            "diff --git a/src/real.rs b/src/real.rs\n"
            "new file mode 100644\n"
            "index 0000000..1111111\n"
            "--- /dev/null\n"
            "+++ b/src/real.rs\n"
            "@@ -0,0 +1,2 @@\n"
            "+// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later\n"
            "+pub fn ok() {}\n"
        )
        self.write("gpu/patches/reims-vgpu/dashes.patch", body_with_dashes)
        # CRLF patch with valid Upstream-Status and valid inner SPDX.
        crlf_patch = make_patch(
            "crlf patch",
            diff_body=(
                "diff --git a/src/crlf.rs b/src/crlf.rs\n"
                "new file mode 100644\n"
                "index 0000000..1111111\n"
                "--- /dev/null\n"
                "+++ b/src/crlf.rs\n"
                "@@ -0,0 +1,2 @@\n"
                "+// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later\n"
                "+pub fn crlf() {}\n"
            ),
        ).replace("\n", "\r\n")
        (self.repo / "gpu/patches/reims-vgpu/crlf.patch").write_bytes(
            crlf_patch.encode("utf-8")
        )
        self.write(
            "gpu/patches/reims-vgpu/series",
            "legacy.patch\ndashes.patch\ncrlf.patch\n",
        )
        self.commit("add dashes and crlf patches", signoff=True)
        self.assert_ok("--base", self.base)

        # CRLF patch with Upstream-Status ONLY in diff body must still fail.
        bad_crlf = make_patch(
            "bad crlf",
            upstream_status=None,
            diff_body=(
                "diff --git a/a.txt b/a.txt\n"
                "index 1111111..2222222 100644\n"
                "--- a/a.txt\n"
                "+++ b/a.txt\n"
                "@@ -1 +1,2 @@\n"
                " x\n"
                "+Upstream-Status: Pending\n"
            ),
        ).replace("\n", "\r\n")
        (self.repo / "gpu/patches/reims-vgpu/crlf.patch").write_bytes(
            bad_crlf.encode("utf-8")
        )
        self.assert_fails("--patches-only", contains="missing Upstream-Status: trailer")

    def test_immune_to_user_git_config_diff_renames_and_show_signature(self):
        self.git("config", "diff.renames", "false")
        self.git("config", "log.showSignature", "true")
        self.git("mv", "kernel/legacy.cpp", "kernel/legacy_moved.cpp")
        self.commit("rename with diff.renames=false", signoff=True)
        self.assert_ok("--base", self.base)

        # Verify unsigned commit SHA is still reported cleanly with log.showSignature=true.
        bad = self.commit("unsigned with showSignature", signoff=False)
        out = self.assert_fails("--base", self.base, contains=f"commit {bad[:12]}")
        self.assertNotIn("gpg:", out)


if __name__ == "__main__":
    unittest.main()
