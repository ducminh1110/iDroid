// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"io"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"sync"
	"syscall"
	"testing"

	apfs "github.com/blacktop/go-apfs"
	"github.com/blacktop/go-apfs/types"
	"golang.org/x/sys/unix"
)

func TestInstallEntries(t *testing.T) {
	const cache = "dyld_shared_cache_arm64e"
	regular := func(name string) apfs.Entry {
		return apfs.Entry{Name: name, Type: uint16(types.DT_REG)}
	}
	main, large := regular(cache), regular(cache+".81.dyldlinkedit")
	other := regular("other.symbols")
	entries := []apfs.Entry{main, regular(cache + ".atlas"), large, regular(cache + ".symbols"), regular(cache + ".map"), other}
	for _, dir := range []string{iosCacheDir, macCacheDir} {
		filter := installEntries(false, dir)
		if got := filter(dir, slices.Clone(entries)); !slices.Equal(got, []apfs.Entry{large, main, other}) {
			t.Errorf("cache in %s: %v", dir, got)
		}
		if got := filter(dir+"/nested", slices.Clone(entries)); !slices.Equal(got, entries) {
			t.Errorf("filtered another directory: %v", got)
		}
	}
	if got := installEntries(true, "")(iosCacheDir, slices.Clone(entries)); !slices.Equal(got, entries) {
		t.Errorf("filtered the wrong volume: %v", got)
	}
	watch := installEntries(true, iosCacheDir)
	if got := watch("", []apfs.Entry{regular(".file"), other}); !slices.Equal(got, []apfs.Entry{other}) {
		t.Errorf("system root: %v", got)
	}
	if got := watch(iosCacheDir, slices.Clone(entries)); !slices.Equal(got, []apfs.Entry{large, main, other}) {
		t.Errorf("system cache: %v", got)
	}
}

// A small volume exercises the worker ordering without any firmware fixtures.
type testVolume struct {
	dirs  map[uint64][]apfs.Entry
	files map[uint64]*apfs.File
}

func (v testVolume) ReadDirID(id uint64) ([]apfs.Entry, error) { return v.dirs[id], nil }
func (v testVolume) Readlink(id uint64) (string, error)        { return "first", nil }
func (v testVolume) OpenFileID(id uint64) (*apfs.File, error)  { return v.files[id], nil }

// A subcache can finish before the main file. Its rebase is not idempotent,
// and only the final patch step knows which UUID's patches to apply.
func TestInstallSubcache(t *testing.T) {
	root := t.TempDir()
	dir := filepath.Join(root, iosCacheDir)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	b := patchCacheFile(0x1000)
	le.PutUint32(b[0x138:], 0x200)
	le.PutUint32(b[0x13c:], 1)
	le.PutUint64(b[0x200+8:], 0x1000)
	le.PutUint64(b[0x200+16:], 0x1000)
	le.PutUint64(b[0x200+24:], 0x300)
	le.PutUint64(b[0x200+32:], 26)
	le.PutUint32(b[0x300:], 5)
	le.PutUint32(b[0x304:], 0x1000)
	le.PutUint32(b[0x308:], 1)
	le.PutUint64(b[0x310:], 0x10000)
	le.PutUint16(b[0x318:], 0x88)
	le.PutUint64(b[0x1088:], 0x123)
	v := testVolume{files: map[uint64]*apfs.File{1: {ReaderAt: bytes.NewReader(b), Size: int64(len(b))}}}
	e := &extractor{extractOptions: installOptions(root, false, iosCacheDir)}
	const main = "dyld_shared_cache_arm64e"
	first := &fileTarget{path: filepath.Join(dir, main+".01.dylddata")}
	alias := filepath.Join(root, "alias")
	for _, path := range []string{alias, first.path} {
		if err := e.unpack(v, make([]byte, 1024), fileJob{id: 1, path: path, first: first}); err != nil {
			t.Fatal(err)
		}
	}
	check := func(want uint32) {
		t.Helper()
		got, err := os.ReadFile(alias)
		if err != nil {
			t.Fatal(err)
		}
		if rebased := le.Uint64(got[0x1088:]); rebased != 0x10123 {
			t.Fatalf("rebase: got %#x", rebased)
		}
		if word := le.Uint32(got[0x1040:]); word != want {
			t.Fatalf("patch: got %#x, want %#x", word, want)
		}
	}
	check(0x11111111)
	const id = "00000000000000000000000000000000"
	old := activePatches
	patchesByCache[id] = []codePatch{{addr: 0x10040, words: []uint32{0x22222222}}}
	defer func() { delete(patchesByCache, id); activePatches = old }()
	if err := os.WriteFile(filepath.Join(dir, main), make([]byte, 0x100), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := patchCache(dir); err != nil {
		t.Fatal(err)
	}
	check(0x22222222)
}

func TestExtractWorkers(t *testing.T) {
	root := t.TempDir()
	mask := syscall.Umask(extractMask)
	defer syscall.Umask(mask)
	const data = "the same file"
	v := testVolume{
		dirs: map[uint64][]apfs.Entry{
			1: {
				{ID: 2, Name: "first", Type: uint16(types.DT_REG)},
				{ID: 3, Name: "parent", Type: uint16(types.DT_DIR)},
				{ID: 4, Name: "sym", Type: uint16(types.DT_LNK)},
			},
			3: {
				{ID: 2, Name: "alias", Type: uint16(types.DT_REG)},
				{ID: 2, Name: "another", Type: uint16(types.DT_REG)},
				{ID: 5, Name: "empty", Type: uint16(types.DT_DIR)},
				{ID: 6, Name: "exec", Type: uint16(types.DT_REG)},
			},
		},
		files: map[uint64]*apfs.File{
			2: {Mode: 0o464, ReaderAt: strings.NewReader(data), Size: int64(len(data))},
			3: {Mode: os.ModeDir | os.ModeSticky | 0o777},
			5: {Mode: os.ModeDir | 0o555},
			6: {Mode: 0o555},
		},
	}
	path := func(name string) string { return filepath.Join(root, name) }
	if err := os.WriteFile(path("first"), []byte("old contents to truncate"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.Mkdir(path("parent"), 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path("parent/alias"), []byte("stale"), 0o600); err != nil {
		t.Fatal(err)
	}
	e := &extractor{jobs: make(chan fileJob, 8), first: map[uint64]*fileTarget{}}
	if err := e.dir(v, 1, root, "", nil); err != nil {
		t.Fatal(err)
	}
	close(e.jobs)
	// Process both aliases before the original name. Either worker can win the write.
	original := <-e.jobs
	if original.path != path("first") {
		t.Fatalf("first job: %+v", original)
	}
	var wg sync.WaitGroup
	for j := range e.jobs {
		wg.Go(func() {
			if err := e.unpack(v, make([]byte, 3), j); err != nil {
				t.Error(err)
			}
		})
	}
	wg.Wait()
	if err := e.unpack(v, make([]byte, 3), original); err != nil {
		t.Fatal(err)
	}
	if err := e.finish(); err != nil {
		t.Fatal(err)
	}
	if e.files.Load() != 2 || e.bytes.Load() != int64(len(data)) {
		t.Fatalf("progress counted aliases or directories: %d files, %d bytes", e.files.Load(), e.bytes.Load())
	}
	for name, mode := range map[string]os.FileMode{
		"first": 0o664, "parent": os.ModeDir | os.ModeSticky | 0o777,
		"parent/empty": os.ModeDir | 0o755, "parent/exec": 0o755,
	} {
		info, err := os.Stat(path(name))
		if err != nil || info.Mode() != mode {
			t.Errorf("%s: got %v, %v, want mode %v", name, info, err, mode)
		}
	}
	first, err := os.Stat(path("first"))
	if err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"parent/alias", "parent/another"} {
		alias, err := os.Stat(path(name))
		if err != nil || !os.SameFile(first, alias) {
			t.Fatalf("missing hard link %s: %v", name, err)
		}
	}
	if b, err := os.ReadFile(path("sym")); err != nil || string(b) != data {
		t.Errorf("symlink read %q, %v", b, err)
	}
}

func TestExtractFailedWriteDoesNotLink(t *testing.T) {
	root := t.TempDir()
	v := testVolume{files: map[uint64]*apfs.File{1: {ReaderAt: strings.NewReader("x"), Size: 2}}}
	e := new(extractor)
	first := &fileTarget{path: filepath.Join(root, "first")}
	for _, name := range []string{"first", "alias"} {
		job := fileJob{id: 1, path: filepath.Join(root, name), rel: name, first: first}
		if err := e.unpack(v, make([]byte, 2), job); !errors.Is(err, io.ErrUnexpectedEOF) {
			t.Fatalf("%s: %v", name, err)
		}
	}
	if _, err := os.Stat(filepath.Join(root, "alias")); !os.IsNotExist(err) {
		t.Fatalf("linked an incomplete file: %v", err)
	}
}

func TestExtractPreservesSetuidAndSetgid(t *testing.T) {
	root := t.TempDir()
	mode := os.ModeSetuid | os.ModeSetgid | 0o4555
	v := testVolume{
		dirs: map[uint64][]apfs.Entry{
			1: {{ID: 2, Name: "sudo", Type: uint16(types.DT_REG)}},
		},
		files: map[uint64]*apfs.File{
			2: {Mode: mode, UID: 0, GID: 80, ReaderAt: strings.NewReader("x"), Size: 1},
		},
	}
	e := &extractor{jobs: make(chan fileJob, 1), first: map[uint64]*fileTarget{}}
	if err := e.dir(v, 1, root, "", nil); err != nil {
		t.Fatal(err)
	}
	close(e.jobs)
	for j := range e.jobs {
		if err := e.unpack(v, make([]byte, 1), j); err != nil {
			t.Fatal(err)
		}
	}
	if err := e.finish(); err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(root, "sudo")
	info, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	if info.Mode()&os.ModeSetuid == 0 {
		t.Fatalf("extracted mode %v lost setuid bit", info.Mode())
	}
	if info.Mode()&os.ModeSetgid == 0 {
		t.Fatalf("extracted mode %v lost setgid bit", info.Mode())
	}
	if info.Mode().Perm() != 0o755 {
		t.Fatalf("extracted perm = %#o, want 0755", info.Mode().Perm())
	}
	var owner [8]byte
	n, err := unix.Getxattr(path, "user.idroid.owner", owner[:])
	if err != nil {
		t.Fatal(err)
	}
	if n != len(owner) {
		t.Fatalf("owner xattr size = %d, want %d", n, len(owner))
	}
	if uid, gid := binary.LittleEndian.Uint32(owner[0:4]), binary.LittleEndian.Uint32(owner[4:8]); uid != 0 || gid != 80 {
		t.Fatalf("owner xattr = %d:%d, want 0:80", uid, gid)
	}
}
