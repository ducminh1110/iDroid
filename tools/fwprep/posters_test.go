// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"testing"
)

func TestQuarantineBrokenPosters(t *testing.T) {
	root := t.TempDir()
	store := filepath.Join(root, "private/var/mobile/Library/Application Support",
		"PRBPosterExtensionDataStore/61/Extensions")
	config := func(provider, uuid, role, id string) string {
		dir := filepath.Join(store, provider, "configurations", uuid)
		if err := os.MkdirAll(filepath.Join(dir, "versions/0"), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(dir, posterRoleFile), []byte(role), 0o644); err != nil {
			t.Fatal(err)
		}
		if id != "" {
			if err := os.WriteFile(filepath.Join(dir, posterDescIDFile), []byte(id), 0o644); err != nil {
				t.Fatal(err)
			}
		}
		return dir
	}
	broken := config(clockPosterID, "BROKEN", ambientPosterRole, "")
	kept := []string{
		config(clockPosterID, "GOOD", ambientPosterRole, "some.descriptor"),
		config(clockPosterID, "LOCKSCREEN", "PRPosterRoleLockScreen", ""),
		config("com.apple.other.Poster", "OTHER", ambientPosterRole, ""),
	}

	// Twice: a second run finds nothing left to do.
	for i := 0; i < 2; i++ {
		if err := quarantineBrokenPosters(root); err != nil {
			t.Fatal(err)
		}
	}

	if _, err := os.Stat(broken); !os.IsNotExist(err) {
		t.Errorf("broken configuration still in the store: %v", err)
	}
	if _, err := os.Stat(filepath.Join(root, brokenPostersDir, "BROKEN", posterRoleFile)); err != nil {
		t.Errorf("broken configuration not kept aside: %v", err)
	}
	for _, dir := range kept {
		if _, err := os.Stat(dir); err != nil {
			t.Errorf("%s was moved: %v", filepath.Base(dir), err)
		}
	}
}

func TestQuarantineKeepsEarlierBackupsAndGoesOn(t *testing.T) {
	root := t.TempDir()
	store := filepath.Join(root, "private/var/mobile/Library/Application Support",
		"PRBPosterExtensionDataStore")
	config := func(n, uuid string, descriptor bool) string {
		dir := filepath.Join(store, n, "Extensions", clockPosterID, "configurations", uuid)
		if err := os.MkdirAll(filepath.Join(dir, "versions/0"), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(dir, posterRoleFile), []byte(ambientPosterRole), 0o644); err != nil {
			t.Fatal(err)
		}
		if descriptor { // a descriptor identifier that cannot be read: a directory
			if err := os.MkdirAll(filepath.Join(dir, posterDescIDFile), 0o755); err != nil {
				t.Fatal(err)
			}
		}
		return dir
	}

	// The same UUID in two stores, and once more after a restore: three copies to keep.
	config("60", "SAME", false)
	config("61", "SAME", false)
	if err := quarantineBrokenPosters(root); err != nil {
		t.Fatal(err)
	}
	config("61", "SAME", false)
	if err := quarantineBrokenPosters(root); err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"SAME", "SAME.2", "SAME.3"} {
		if _, err := os.Stat(filepath.Join(root, brokenPostersDir, name, posterRoleFile)); err != nil {
			t.Errorf("backup %s missing: %v", name, err)
		}
	}

	// One that cannot be read does not keep the next one in the store, and is reported.
	bad := config("60", "A-UNREADABLE", true)
	broken := config("61", "B-BROKEN", false)
	err := quarantineBrokenPosters(root)
	if err == nil {
		t.Error("the unreadable configuration was not reported")
	}
	if _, statErr := os.Stat(broken); !os.IsNotExist(statErr) {
		t.Errorf("a configuration after the failing one was left in the store: %v", statErr)
	}
	if _, statErr := os.Stat(bad); statErr != nil {
		t.Errorf("the unreadable configuration was moved: %v", statErr)
	}
}
