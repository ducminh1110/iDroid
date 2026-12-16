// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/blacktop/go-plist"
)

const macAdminGroupRel = "private/var/db/dslocal/nodes/Default/groups/admin.plist"

func macPlistStrings(v any) []string {
	switch s := v.(type) {
	case []string:
		return s
	case []any:
		out := make([]string, 0, len(s))
		for _, item := range s {
			if str, ok := item.(string); ok {
				out = append(out, str)
			}
		}
		return out
	}
	return nil
}

func readMacPlist(t *testing.T, path string) map[string]any {
	t.Helper()
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var rec map[string]any
	if _, err := plist.Unmarshal(raw, &rec); err != nil {
		t.Fatal(err)
	}
	return rec
}

func TestEnsureMacAdminGroup(t *testing.T) {
	t.Run("adds darwin and keeps existing admin members", func(t *testing.T) {
		root := t.TempDir()
		path := filepath.Join(root, macAdminGroupRel)
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := writePlist(path, map[string]any{
			"name":         []string{"admin"},
			"gid":          []string{"80"},
			"users":        []string{"root"},
			"groupmembers": []string{"ROOT-GUID"},
		}); err != nil {
			t.Fatal(err)
		}
		if err := ensureMacAdminGroup(root); err != nil {
			t.Fatal(err)
		}
		got := readMacPlist(t, path)
		if members := macPlistStrings(got["users"]); !reflect.DeepEqual(members, []string{"root", "darwin"}) {
			t.Fatalf("users = %#v, want [root darwin]", members)
		}
		if guids := macPlistStrings(got["groupmembers"]); !reflect.DeepEqual(guids, []string{"ROOT-GUID", "DAC00501-0000-4000-8000-000000000501"}) {
			t.Fatalf("groupmembers = %#v, want root GUID and darwin GUID", guids)
		}
		if _, ok := got["GroupMembership"]; ok {
			t.Fatalf("unexpected Directory Services attribute GroupMembership in %#v", got)
		}
		if _, ok := got["GroupMembers"]; ok {
			t.Fatalf("unexpected Directory Services attribute GroupMembers in %#v", got)
		}
		if st, err := os.Stat(path); err != nil || st.Mode().Perm() != 0o644 {
			t.Fatalf("admin.plist mode = %v (%v), want 0644", st.Mode().Perm(), err)
		}
		if err := ensureMacAdminGroup(root); err != nil {
			t.Fatal(err)
		}
		got = readMacPlist(t, path)
		if members := macPlistStrings(got["users"]); !reflect.DeepEqual(members, []string{"root", "darwin"}) {
			t.Fatalf("second call changed users = %#v", members)
		}
		if guids := macPlistStrings(got["groupmembers"]); len(guids) != 2 {
			t.Fatalf("second call changed groupmembers = %#v", guids)
		}
	})

	t.Run("respects later deliberate removal", func(t *testing.T) {
		root := t.TempDir()
		if err := ensureMacAdminGroup(root); err != nil {
			t.Fatal(err)
		}
		path := filepath.Join(root, macAdminGroupRel)
		if err := writePlist(path, map[string]any{
			"name":         []string{"admin"},
			"gid":          []string{"80"},
			"users":        []string{"root"},
			"groupmembers": []string{"ROOT-GUID"},
		}); err != nil {
			t.Fatal(err)
		}
		if err := ensureMacAdminGroup(root); err != nil {
			t.Fatal(err)
		}
		got := readMacPlist(t, path)
		if members := macPlistStrings(got["users"]); !reflect.DeepEqual(members, []string{"root"}) {
			t.Fatalf("users = %#v, want deliberate removal preserved", members)
		}
		if guids := macPlistStrings(got["groupmembers"]); !reflect.DeepEqual(guids, []string{"ROOT-GUID"}) {
			t.Fatalf("groupmembers = %#v, want deliberate removal preserved", guids)
		}
	})

	t.Run("creates the group when missing", func(t *testing.T) {
		root := t.TempDir()
		if err := ensureMacAdminGroup(root); err != nil {
			t.Fatal(err)
		}
		got := readMacPlist(t, filepath.Join(root, macAdminGroupRel))
		if !reflect.DeepEqual(macPlistStrings(got["name"]), []string{"admin"}) ||
			!reflect.DeepEqual(macPlistStrings(got["gid"]), []string{"80"}) {
			t.Fatalf("created admin group = %#v", got)
		}
		if members := macPlistStrings(got["users"]); !reflect.DeepEqual(members, []string{"darwin"}) {
			t.Fatalf("users = %#v, want [darwin]", members)
		}
		if guids := macPlistStrings(got["groupmembers"]); !reflect.DeepEqual(guids, []string{"DAC00501-0000-4000-8000-000000000501"}) {
			t.Fatalf("groupmembers = %#v, want darwin GUID", guids)
		}
	})

	t.Run("corrupt plist errors without clobbering", func(t *testing.T) {
		root := t.TempDir()
		path := filepath.Join(root, macAdminGroupRel)
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
		corrupt := []byte("not a plist")
		if err := os.WriteFile(path, corrupt, 0o644); err != nil {
			t.Fatal(err)
		}
		if err := ensureMacAdminGroup(root); err == nil {
			t.Fatal("ensureMacAdminGroup succeeded on corrupt admin.plist")
		}
		got, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		if string(got) != string(corrupt) {
			t.Fatalf("corrupt admin.plist was modified: got %q, want %q", got, corrupt)
		}
	})
}

func TestJobCmdAddsAdminGroupToPreparedRoot(t *testing.T) {
	root := t.TempDir()
	cs := filepath.Join(root, "System/Library/CoreServices")
	if err := os.MkdirAll(cs, 0o755); err != nil {
		t.Fatal(err)
	}
	b, err := plist.Marshal(map[string]any{"ProductName": "macOS"}, plist.XMLFormat)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(cs, "SystemVersion.plist"), b, 0o644); err != nil {
		t.Fatal(err)
	}
	dyldDir := filepath.Join(root, "System/Library/dyld")
	if err := os.MkdirAll(dyldDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dyldDir, "dyld_shared_cache_arm64e"), []byte("not-a-cache"), 0o644); err != nil {
		t.Fatal(err)
	}
	stampPath := filepath.Join(root, "System/Library/Caches/idroid/cache-patches.version")
	if err := os.MkdirAll(filepath.Dir(stampPath), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(stampPath, []byte("mac-3\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	adminPath := filepath.Join(root, macAdminGroupRel)
	if err := os.MkdirAll(filepath.Dir(adminPath), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(adminPath, map[string]any{
		"name":         []string{"admin"},
		"gid":          []string{"80"},
		"users":        []string{"root"},
		"groupmembers": []string{"ROOT-GUID"},
	}); err != nil {
		t.Fatal(err)
	}
	sudoPath := filepath.Join(root, "usr/bin/sudo")
	if err := os.MkdirAll(filepath.Dir(sudoPath), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(sudoPath, []byte("sudo"), 0o511); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(sudoPath, 0o511); err != nil {
		t.Fatal(err)
	}

	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatal(err)
	}
	got := readMacPlist(t, adminPath)
	if members := macPlistStrings(got["users"]); !reflect.DeepEqual(members, []string{"root", "darwin"}) {
		t.Fatalf("users = %#v, want [root darwin]", members)
	}
	if guids := macPlistStrings(got["groupmembers"]); !reflect.DeepEqual(guids, []string{"ROOT-GUID", "DAC00501-0000-4000-8000-000000000501"}) {
		t.Fatalf("groupmembers = %#v, want root GUID and darwin GUID", guids)
	}
	if b, err := os.ReadFile(stampPath); err != nil || string(b) != macCachePatchVersion {
		t.Fatalf("cache-patches.version = %q (%v), want %q", b, err, macCachePatchVersion)
	}
	sudoInfo, err := os.Stat(sudoPath)
	if err != nil {
		t.Fatal(err)
	}
	if sudoInfo.Mode()&os.ModeSetuid == 0 {
		t.Fatalf("prepared sudo mode %v lost setuid bit", sudoInfo.Mode())
	}
	if sudoInfo.Mode().Perm() != 0o511 {
		t.Fatalf("prepared sudo perm = %#o, want 0511", sudoInfo.Mode().Perm())
	}
	setuidStamp := filepath.Join(root, "System/Library/Caches/idroid/setuid-modes.version")
	if b, err := os.ReadFile(setuidStamp); err != nil || string(b) != "1\n" {
		t.Fatalf("setuid-modes.version = %q (%v), want 1", b, err)
	}
}

func TestSealMacSystemFilesPreservesSetuid(t *testing.T) {
	root := t.TempDir()
	path := filepath.Join(root, "usr/bin/sudo")
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte("sudo"), 0o711); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(path, os.ModeSetuid|0o711); err != nil {
		t.Fatal(err)
	}
	if err := sealMacSystemFiles(root); err != nil {
		t.Fatal(err)
	}
	info, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	if info.Mode()&os.ModeSetuid == 0 {
		t.Fatalf("sealed sudo mode %v lost setuid bit", info.Mode())
	}
	if info.Mode().Perm() != 0o511 {
		t.Fatalf("sealed sudo perm = %#o, want 0511", info.Mode().Perm())
	}
}
