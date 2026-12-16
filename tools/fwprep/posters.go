// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
)

// PosterBoard keeps each poster as a directory
// PRBPosterExtensionDataStore/<n>/Extensions/<provider>/configurations/<UUID>, with its role
// in one file and the identifier of the descriptor it was made from in another. It takes
// every StandBy (ambient role) Clock configuration to have the second: PBFAmbientRoleCoordinator
// makes a PRPosterDescriptor from the configuration's path when it finalizes a change, and
// -[PRPosterDescriptor _initWithPath:] asserts on a path without a descriptorIdentifier
// ("descriptors must have descriptorIdentifiers"). PosterBoard then dies each time it starts,
// for as long as iOS runs, and the configuration stays for the next boot.
//
// quarantineBrokenPosters (`fwprep job`, before every boot) moves such a configuration out of
// the store into brokenPostersDir; PosterBoard passes over a poster it no longer finds.
// Nothing is deleted, and only an ambient Clock configuration with no identifier is touched.
const (
	brokenPostersDir  = "private/var/mobile/Library/iDroidBrokenPosters"
	clockPosterID     = "com.apple.ClockPoster.ClockPosterExtension"
	ambientPosterRole = "PRPosterRoleAmbient"
	posterRoleFile    = "com.apple.posterkit.role.identifier"
	posterDescIDFile  = "com.apple.posterkit.provider.descriptor.identifier"
)

func quarantineBrokenPosters(root string) error {
	// Globbed inside the root, so that nothing in its own path is read as a pattern.
	found, err := fs.Glob(os.DirFS(root), "private/var/mobile/Library/Application Support/"+
		"PRBPosterExtensionDataStore/*/Extensions/"+clockPosterID+"/configurations/*")
	if err != nil {
		return err
	}
	// One configuration that cannot be read or moved must not leave the ones after it in the
	// store, where PosterBoard would meet them at every boot: go on, and report all failures.
	var failed []error
	for _, rel := range found {
		dir := filepath.Join(root, filepath.FromSlash(rel))
		role, err := os.ReadFile(filepath.Join(dir, posterRoleFile))
		if err != nil || strings.TrimSpace(string(role)) != ambientPosterRole {
			continue
		}
		// Only a configuration that is there to be loaded: one with its versions.
		if info, err := os.Stat(filepath.Join(dir, "versions")); err != nil || !info.IsDir() {
			continue
		}
		id, err := os.ReadFile(filepath.Join(dir, posterDescIDFile))
		if err == nil && len(id) > 0 {
			continue
		}
		if err != nil && !os.IsNotExist(err) {
			failed = append(failed, err)
			continue
		}
		if err := moveAsideBrokenPoster(root, dir); err != nil {
			failed = append(failed, err)
			continue
		}
		fmt.Println("moved aside StandBy poster without a descriptor identifier:", filepath.Base(dir))
	}
	return errors.Join(failed...)
}

// moveAsideBrokenPoster keeps the configuration under its UUID in brokenPostersDir, or under
// UUID.2, UUID.3, ... when that name is taken (the same UUID in another store, or a
// configuration restored and quarantined again): an earlier copy is never replaced.
func moveAsideBrokenPoster(root, dir string) error {
	base := filepath.Join(root, brokenPostersDir, filepath.Base(dir))
	dst := base
	for n := 2; ; n++ {
		if _, err := os.Lstat(dst); os.IsNotExist(err) {
			break
		} else if err != nil {
			return err
		}
		dst = fmt.Sprintf("%s.%d", base, n)
	}
	return moveReplace(dir, dst)
}
