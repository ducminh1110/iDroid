// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"testing"

	"github.com/blacktop/go-plist"
)

func writeTestApp(t *testing.T, dir, bundleID, version string) {
	t.Helper()
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(filepath.Join(dir, "Info.plist"), map[string]any{
		"CFBundleIdentifier": bundleID,
		"CFBundleVersion":    version,
	}); err != nil {
		t.Fatal(err)
	}
}

func TestStageSystemApps(t *testing.T) {
	root := t.TempDir()
	staged := filepath.Join(root, "private/var/staged_system_apps")
	bundles := filepath.Join(root, "private/var/containers/Bundle/Application")
	placeholders := filepath.Join(root, "System/Library/AppPlaceholders")

	writeTestApp(t, filepath.Join(staged, "Calculator.app"), "com.apple.calculator", "1")
	writeTestApp(t, filepath.Join(staged, "EmojiPoster.app"), "com.apple.EmojiPoster", "1")
	if err := os.WriteFile(filepath.Join(staged, ".DS_Store"), []byte("ignore"), 0o644); err != nil {
		t.Fatal(err)
	}
	// Pre-existing built-in app without a placeholder must remain in /Applications;
	// pruned poster proxy apps in /Applications must move to .pruned;
	// placeholder-backed apps previously staged into /Applications by an older fwprep
	// must migrate into bundle containers and clear stale LaunchServices caches.
	writeTestApp(t, filepath.Join(root, "Applications/Preferences.app"), "com.apple.Preferences", "1")
	writeTestApp(t, filepath.Join(root, "Applications/PridePosterApp.app"), "com.apple.PridePoster", "1")
	writeTestApp(t, filepath.Join(root, "Applications/Home.app"), "com.apple.Home", "1")
	if err := os.MkdirAll(filepath.Join(placeholders, "Home.app"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(placeholders, "PridePosterApp.app"), 0o755); err != nil {
		t.Fatal(err)
	}
	lsCache := filepath.Join(root, "private/var/mobile/Containers/Data/InternalDaemon/UUID/Library/Caches/com.apple.LaunchServices-1-v2.csstore")
	if err := os.MkdirAll(filepath.Dir(lsCache), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(lsCache, []byte("stale"), 0o644); err != nil {
		t.Fatal(err)
	}

	if err := stageSystemApps(root); err != nil {
		t.Fatalf("stageSystemApps: %v", err)
	}

	// Both Calculator.app (from staged_system_apps) and Home.app (migrated from /Applications)
	// must now live in bundle containers with valid containermanagerd metadata.
	got := existingBundleContainers(bundles)
	for _, tc := range []struct {
		id, app string
	}{
		{"com.apple.calculator", "Calculator.app"},
		{"com.apple.Home", "Home.app"},
	} {
		dir, ok := got[tc.id]
		if !ok {
			t.Fatalf("missing bundle container for %s (got %v)", tc.id, got)
		}
		if _, err := os.Stat(filepath.Join(dir, tc.app, "Info.plist")); err != nil {
			t.Fatalf("%s missing in bundle container %s: %v", tc.app, dir, err)
		}
		raw, err := os.ReadFile(filepath.Join(dir, mcmMetadataFile))
		if err != nil {
			t.Fatalf("read metadata for %s: %v", tc.id, err)
		}
		var meta map[string]any
		if _, err := plist.Unmarshal(raw, &meta); err != nil {
			t.Fatalf("unmarshal metadata for %s: %v", tc.id, err)
		}
		if meta["MCMMetadataUUID"] != filepath.Base(dir) {
			t.Fatalf("%s MCMMetadataUUID = %v, want %s", tc.id, meta["MCMMetadataUUID"], filepath.Base(dir))
		}
		if meta["MCMMetadataContentClass"] != uint64(1) && meta["MCMMetadataContentClass"] != int64(1) {
			t.Fatalf("%s MCMMetadataContentClass = %#v, want 1", tc.id, meta["MCMMetadataContentClass"])
		}
	}
	if _, err := os.Stat(filepath.Join(staged, "Calculator.app")); !os.IsNotExist(err) {
		t.Fatalf("staged Calculator.app still exists: %v", err)
	}
	if _, err := os.Stat(filepath.Join(root, "Applications/Home.app")); !os.IsNotExist(err) {
		t.Fatalf("migrated Home.app still in /Applications: %v", err)
	}
	if _, err := os.Stat(lsCache); !os.IsNotExist(err) {
		t.Fatalf("stale LaunchServices cache should have been cleared on migration: %v", err)
	}
	for _, poster := range []string{"EmojiPoster.app", "PridePosterApp.app"} {
		if _, err := os.Stat(filepath.Join(root, "Applications", poster)); !os.IsNotExist(err) {
			t.Fatalf("poster proxy %s should not be in /Applications", poster)
		}
		if _, err := os.Stat(filepath.Join(staged, ".pruned", poster)); err != nil {
			t.Fatalf("poster proxy %s missing from .pruned: %v", poster, err)
		}
	}
	if _, err := os.Stat(filepath.Join(staged, ".DS_Store")); err != nil {
		t.Fatalf("non-.app file should be left alone: %v", err)
	}
	if _, err := os.Stat(filepath.Join(root, "Applications/Preferences.app")); err != nil {
		t.Fatalf("existing built-in /Applications app missing: %v", err)
	}

	// Second call must be a clean no-op and must not remove fresh LaunchServices caches.
	if err := os.WriteFile(lsCache, []byte("fresh"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := stageSystemApps(root); err != nil {
		t.Fatalf("second stageSystemApps: %v", err)
	}
	if _, err := os.Stat(lsCache); err != nil {
		t.Fatalf("fresh LaunchServices cache should not be cleared on no-op run: %v", err)
	}

	// Deleting a bundle container (as installd does on uninstall) must stay deleted across runs.
	homeDir := got["com.apple.Home"]
	if err := os.RemoveAll(homeDir); err != nil {
		t.Fatal(err)
	}
	if err := stageSystemApps(root); err != nil {
		t.Fatalf("post-delete stageSystemApps: %v", err)
	}
	if _, ok := existingBundleContainers(bundles)["com.apple.Home"]; ok {
		t.Fatalf("deleted com.apple.Home reappeared after stageSystemApps")
	}

	// Re-staging over an existing bundle container replaces it in place without duplicating UUIDs
	// and drops any stale SerializedPlaceholder.ipa.
	calcDir := got["com.apple.calculator"]
	stalePlaceholder := filepath.Join(calcDir, "SerializedPlaceholder.ipa")
	if err := os.WriteFile(stalePlaceholder, []byte("old"), 0o644); err != nil {
		t.Fatal(err)
	}
	writeTestApp(t, filepath.Join(staged, "Calculator.app"), "com.apple.calculator", "2")
	if err := stageSystemApps(root); err != nil {
		t.Fatalf("overwrite stageSystemApps: %v", err)
	}
	if got2 := existingBundleContainers(bundles); len(got2) != 1 || got2["com.apple.calculator"] != calcDir {
		t.Fatalf("re-staging duplicated or moved container: got %v, want only %s", got2, calcDir)
	}
	b, err := os.ReadFile(filepath.Join(calcDir, "Calculator.app/Info.plist"))
	if err != nil {
		t.Fatal(err)
	}
	var info map[string]any
	if _, err := plist.Unmarshal(b, &info); err != nil || info["CFBundleVersion"] != "2" {
		t.Fatalf("overwritten Info.plist wrong: %v, %v", info, err)
	}
	if _, err := os.Stat(stalePlaceholder); !os.IsNotExist(err) {
		t.Fatalf("stale SerializedPlaceholder.ipa not removed on re-stage: %v", err)
	}
}

func TestMarkMigrated(t *testing.T) {
	root := t.TempDir()
	v := filepath.Join(root, "private/var")
	if err := os.MkdirAll(filepath.Join(v, "mobile/Library/Preferences"), 0o755); err != nil {
		t.Fatal(err)
	}
	sysDir := filepath.Join(root, "System/Library/CoreServices")
	if err := os.MkdirAll(sysDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(filepath.Join(sysDir, "SystemVersion.plist"), map[string]any{
		"ProductBuildVersion": "24B156",
		"ProductVersion":      "27.2.1",
	}); err != nil {
		t.Fatal(err)
	}

	if err := markMigrated(root, v); err != nil {
		t.Fatalf("markMigrated: %v", err)
	}
	migPath := filepath.Join(v, "mobile/Library/Preferences/com.apple.migration.plist")
	b, err := os.ReadFile(migPath)
	if err != nil {
		t.Fatalf("read migration plist: %v", err)
	}
	var got map[string]any
	if _, err := plist.Unmarshal(b, &got); err != nil {
		t.Fatalf("unmarshal migration plist: %v", err)
	}
	if got["LastSystemVersion"] != "24B156" {
		t.Fatalf("LastSystemVersion = %v, want 24B156", got["LastSystemVersion"])
	}
	res, ok := got["DMLastMigrationResults"].(map[string]any)
	if !ok || res["buildVersion"] != "24B156" || res["success"] != true {
		t.Fatalf("DMLastMigrationResults = %#v", got["DMLastMigrationResults"])
	}

	// Existing migration plist must be preserved across subsequent runs.
	if err := writePlist(migPath, map[string]any{"LastSystemVersion": "CUSTOM"}); err != nil {
		t.Fatal(err)
	}
	if err := markMigrated(root, v); err != nil {
		t.Fatalf("second markMigrated: %v", err)
	}
	b, _ = os.ReadFile(migPath)
	got = nil
	plist.Unmarshal(b, &got)
	if got["LastSystemVersion"] != "CUSTOM" {
		t.Fatalf("existing migration plist overwritten: %#v", got)
	}
}

func TestPruneLaunchdCache(t *testing.T) {
	// Guard against accidental duplicates or overlap between core keep and disabled sets.
	seen := make(map[string]bool, len(launchdDisabledLabels))
	for _, lbl := range launchdDisabledLabels {
		if seen[lbl] {
			t.Fatalf("duplicate label %q in launchdDisabledLabels", lbl)
		}
		seen[lbl] = true
		if launchdCoreKeepLabels[lbl] {
			t.Fatalf("label %q is in both launchdDisabledLabels and launchdCoreKeepLabels", lbl)
		}
	}

	seenAx := make(map[string]bool, len(launchdDisabledAppExtensions))
	for _, ax := range launchdDisabledAppExtensions {
		if seenAx[ax] {
			t.Fatalf("duplicate appex %q in launchdDisabledAppExtensions", ax)
		}
		seenAx[ax] = true
	}

	root := t.TempDir()
	// Missing launchd.plist is a clean no-op.
	if err := pruneLaunchdCache(root); err != nil {
		t.Fatalf("pruneLaunchdCache (missing): %v", err)
	}

	xpcDir := filepath.Join(root, "System/Library/xpc")
	if err := os.MkdirAll(xpcDir, 0o755); err != nil {
		t.Fatal(err)
	}
	origDoc := map[string]any{
		"VersionNumber": uint64(42),
		"AppExtensions": map[string]any{
			"/System/Library/ExtensionKit/Extensions/MercuryPosterExtension.appex": map[string]any{"_executablePath": "mercury"},
			"/System/Library/ExtensionKit/Extensions/PhotosPosterProvider.appex":   map[string]any{"_executablePath": "photos"},
		},
		"LaunchDaemons": map[string]any{
			"/System/Library/LaunchDaemons/com.apple.SpringBoard.plist": map[string]any{
				"Label":        "com.apple.SpringBoard",
				"RunAtLoad":    true,
				"KeepAlive":    true,
				"MachServices": map[string]any{"com.apple.springboard.services": true},
			},
			"/System/Library/LaunchDaemons/com.apple.coreduetd.plist": map[string]any{
				"Label":        "com.apple.coreduetd",
				"RunAtLoad":    true,
				"LaunchEvents": map[string]any{"com.apple.notifyd.matching": map[string]any{}},
				"MachServices": map[string]any{"com.apple.coreduetd": true},
			},
			"/System/Library/LaunchDaemons/com.apple.mobile.installd.plist": map[string]any{
				"Label":        "com.apple.mobile.installd",
				"Program":      "/usr/libexec/installd",
				"RunAtLoad":    true,
				"KeepAlive":    map[string]any{"SuccessfulExit": false},
				"LaunchEvents": map[string]any{"com.apple.xpc.activity": map[string]any{}},
				"MachServices": map[string]any{"com.apple.mobile.installd": true},
			},
		},
	}
	cachePath := filepath.Join(xpcDir, "launchd.plist")
	if err := writePlist(cachePath, origDoc); err != nil {
		t.Fatal(err)
	}
	origBytes, err := os.ReadFile(cachePath)
	if err != nil {
		t.Fatal(err)
	}

	if err := pruneLaunchdCache(root); err != nil {
		t.Fatalf("pruneLaunchdCache: %v", err)
	}
	// Original backup preserved byte-for-byte.
	bakBytes, err := os.ReadFile(cachePath + ".orig")
	if err != nil || string(bakBytes) != string(origBytes) {
		t.Fatalf("launchd.plist.orig mismatch: err=%v", err)
	}

	b, err := os.ReadFile(cachePath)
	if err != nil {
		t.Fatal(err)
	}
	var got map[string]any
	if _, err := plist.Unmarshal(b, &got); err != nil {
		t.Fatalf("unmarshal pruned: %v", err)
	}
	appex, ok := got["AppExtensions"].(map[string]any)
	if !ok {
		t.Fatalf("top-level AppExtensions lost: %#v", got["AppExtensions"])
	}
	if _, ok := appex["/System/Library/ExtensionKit/Extensions/MercuryPosterExtension.appex"]; !ok {
		t.Fatalf("default MercuryPosterExtension was unexpectedly removed")
	}
	if _, ok := appex["/System/Library/ExtensionKit/Extensions/PhotosPosterProvider.appex"]; !ok {
		t.Fatalf("PhotosPosterProvider was removed from AppExtensions: a chosen poster needs its extension")
	}
	lds := got["LaunchDaemons"].(map[string]any)

	sb := lds["/System/Library/LaunchDaemons/com.apple.SpringBoard.plist"].(map[string]any)
	if sb["RunAtLoad"] != true || sb["KeepAlive"] != true {
		t.Fatalf("core SpringBoard modified: %#v", sb)
	}

	if _, ok := lds["/System/Library/LaunchDaemons/com.apple.coreduetd.plist"]; ok {
		t.Fatalf("coreduetd was not removed from LaunchDaemons")
	}

	inst := lds["/System/Library/LaunchDaemons/com.apple.mobile.installd.plist"].(map[string]any)
	if inst["Disabled"] == true {
		t.Fatalf("installd should stay enabled on-demand, got Disabled=true")
	}
	for _, k := range []string{"RunAtLoad", "KeepAlive", "LaunchEvents"} {
		if _, ok := inst[k]; ok {
			t.Fatalf("installd still has %s", k)
		}
	}
	if _, ok := inst["MachServices"].(map[string]any); !ok {
		t.Fatalf("installd MachServices lost: %#v", inst)
	}
	if inst["Program"] != "/usr/libexec/installd" {
		t.Fatalf("installd Program changed: %#v", inst["Program"])
	}

	// Second call with matching stamp is a clean no-op; removing stamp re-prunes from .orig.
	if err := pruneLaunchdCache(root); err != nil {
		t.Fatalf("second pruneLaunchdCache: %v", err)
	}
	os.Remove(filepath.Join(xpcDir, ".launchd.pruned"))
	if err := pruneLaunchdCache(root); err != nil {
		t.Fatalf("re-prune from .orig: %v", err)
	}
}

func TestJobMigratesStagedSystemApps(t *testing.T) {
	root := t.TempDir()
	writeTestApp(t, filepath.Join(root, "Applications/Home.app"), "com.apple.Home", "1")
	writeTestApp(t, filepath.Join(root, "Applications/Preferences.app"), "com.apple.Preferences", "1")
	if err := os.MkdirAll(filepath.Join(root, "System/Library/AppPlaceholders/Home.app"), 0o755); err != nil {
		t.Fatal(err)
	}
	watchCache := filepath.Join(root, "private/var/containers/Data/System/UUID/Library/Caches/com.apple.LaunchServices-1-v2.csstore")
	if err := os.MkdirAll(filepath.Dir(watchCache), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(watchCache, []byte("stale"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatalf("jobCmd: %v", err)
	}
	got := existingBundleContainers(filepath.Join(root, "private/var/containers/Bundle/Application"))
	if _, ok := got["com.apple.Home"]; !ok {
		t.Fatalf("jobCmd did not migrate Home.app into bundle container: %v", got)
	}
	if _, err := os.Stat(filepath.Join(root, "Applications/Preferences.app")); err != nil {
		t.Fatalf("built-in Preferences.app should stay in /Applications: %v", err)
	}
	if _, err := os.Stat(watchCache); !os.IsNotExist(err) {
		t.Fatalf("stale watchOS LaunchServices cache was not cleared: %v", err)
	}
}

func TestStageSystemAppsRecovery(t *testing.T) {
	// 1. Interrupted migration: metadata plist exists in a bundle container without the .app
	// yet. Re-running stageSystemApps must move the app into that container instead of deleting it.
	root := t.TempDir()
	bundles := filepath.Join(root, "private/var/containers/Bundle/Application")
	partialDir := filepath.Join(bundles, "11111111-2222-4333-8444-555555555555")
	if err := os.MkdirAll(partialDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(filepath.Join(partialDir, mcmMetadataFile), map[string]any{
		"MCMMetadataIdentifier": "com.apple.Home",
		"MCMMetadataUUID":       filepath.Base(partialDir),
	}); err != nil {
		t.Fatal(err)
	}
	writeTestApp(t, filepath.Join(root, "Applications/Home.app"), "com.apple.Home", "1")
	if err := os.MkdirAll(filepath.Join(root, "System/Library/AppPlaceholders/Home.app"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := stageSystemApps(root); err != nil {
		t.Fatalf("stageSystemApps recovery: %v", err)
	}
	if _, err := os.Stat(filepath.Join(partialDir, "Home.app/Info.plist")); err != nil {
		t.Fatalf("app lost during interrupted-migration recovery: %v", err)
	}

	// 2. Partial migration failure: if one app migrates and a later one fails, stale
	// LaunchServices caches must still be cleared so lsd does not keep stale /Applications paths.
	root2 := t.TempDir()
	writeTestApp(t, filepath.Join(root2, "Applications/AApp.app"), "com.apple.AApp", "1")
	if err := os.MkdirAll(filepath.Join(root2, "Applications/BApp.app"), 0o755); err != nil {
		t.Fatal(err) // intentionally missing Info.plist to trigger error after AApp migrates
	}
	for _, n := range []string{"AApp.app", "BApp.app"} {
		if err := os.MkdirAll(filepath.Join(root2, "System/Library/AppPlaceholders", n), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	lsCache := filepath.Join(root2, "private/var/mobile/Containers/Data/InternalDaemon/UUID/Library/Caches/com.apple.LaunchServices-1-v2.csstore")
	if err := os.MkdirAll(filepath.Dir(lsCache), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(lsCache, []byte("stale"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := stageSystemApps(root2); err == nil {
		t.Fatalf("expected error for malformed BApp.app, got nil")
	}
	if _, err := os.Stat(lsCache); !os.IsNotExist(err) {
		t.Fatalf("stale LaunchServices cache must be cleared after partial migration")
	}
}

func TestClearSetAside(t *testing.T) {
	root := t.TempDir()
	outside := filepath.Join(t.TempDir(), "kept")
	if err := os.WriteFile(outside, []byte("kept"), 0o644); err != nil {
		t.Fatal(err)
	}
	// No dirs_cleaner yet, as on a Data volume that has not booted.
	clearSetAside(root)
	v := filepath.Join(root, "private/var")
	for _, d := range []string{"dirs_cleaner/4V", "dirs_cleaner/xp/powerlog", "mobile/dirs_cleaner/aB", "tmp/now"} {
		if err := os.MkdirAll(filepath.Join(v, d), 0o700); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.WriteFile(filepath.Join(v, "dirs_cleaner/xp/powerlog/log"), []byte("old"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(outside, filepath.Join(v, "dirs_cleaner/4V/link")); err != nil {
		t.Fatal(err)
	}
	clearSetAside(root)
	for _, d := range []string{"dirs_cleaner", "mobile/dirs_cleaner"} {
		left, err := os.ReadDir(filepath.Join(v, d))
		if err != nil || len(left) != 0 {
			t.Errorf("%s: %d left, %v; want it there and empty", d, len(left), err)
		}
	}
	for _, p := range []string{filepath.Join(v, "tmp/now"), outside} {
		if _, err := os.Stat(p); err != nil {
			t.Errorf("%s is gone: %v", p, err)
		}
	}
}

// A dirs_cleaner that is a link names a path of the guest's; nothing behind it is touched.
func TestClearSetAsideLink(t *testing.T) {
	root, other := t.TempDir(), t.TempDir()
	if err := os.MkdirAll(filepath.Join(other, "dir"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(root, "private/var"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(other, filepath.Join(root, "private/var/dirs_cleaner")); err != nil {
		t.Fatal(err)
	}
	clearSetAside(root)
	if _, err := os.Stat(filepath.Join(other, "dir")); err != nil {
		t.Errorf("deleted through the link: %v", err)
	}
}

// One that cannot be deleted keeps neither the others nor the boot.
func TestClearSetAsideUndeletable(t *testing.T) {
	if os.Geteuid() == 0 {
		t.Skip("root deletes it all the same")
	}
	root := t.TempDir()
	dir := filepath.Join(root, "private/var/dirs_cleaner")
	for _, d := range []string{"aa/kept", "bb/gone"} {
		if err := os.MkdirAll(filepath.Join(dir, d), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.Chmod(filepath.Join(dir, "aa"), 0o555); err != nil {
		t.Fatal(err)
	}
	defer os.Chmod(filepath.Join(dir, "aa"), 0o755)
	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatalf("fwprep job fails with it: %v", err)
	}
	if _, err := os.Stat(filepath.Join(dir, "bb")); !os.IsNotExist(err) {
		t.Errorf("the one after it is still there: %v", err)
	}
}
