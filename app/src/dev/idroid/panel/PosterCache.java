// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;

/** PosterBoard on 24B156 reuses even an entirely transparent snapshot across boots. */
final class PosterCache {
    private PosterCache() {}

    // Run before launchd. Only visit the two built-in providers' generated scratch
    // caches, never their settings, user images, or links out of the guest root.
    static void refresh(File root) throws IOException {
        File extensions = new File(root.getCanonicalFile(), "private/var/mobile/Library/Application Support/"
                + "PRBPosterExtensionDataStore/61/Extensions");
        for (String provider : new String[]{"com.apple.MercuryPoster", "com.apple.WallpaperKit.CollectionsPoster"}) {
            for (String kind : new String[]{"descriptors", "configurations"}) {
                for (File item : children(new File(new File(extensions, provider), kind))) {
                    for (File version : children(new File(item, "versions"))) {
                        File scratch = new File(version, "scratch");
                        File cache = new File(scratch, "SnapshotCache.cachedb");
                        if (!hasTexture(cache)) continue;
                        // An older build can regenerate ATX after an upgrade.
                        // Preserve any earlier backup and leave active PNGs alone.
                        Path saved = new File(scratch, "SnapshotCache.before-png").toPath();
                        for (int n = 2; Files.exists(saved, LinkOption.NOFOLLOW_LINKS); n++)
                            saved = new File(scratch, "SnapshotCache.before-png-" + n).toPath();
                        Files.move(cache.toPath(), saved);
                    }
                }
            }
        }
    }

    private static File[] children(File dir) throws IOException {
        File[] files = dir.equals(dir.getCanonicalFile()) ? dir.listFiles() : null;
        return files != null ? files : new File[0];
    }

    private static boolean hasTexture(File cache) throws IOException {
        // The resource name stays Composite.atx even when the encoder wrote PNG.
        for (File bundle : children(new File(cache, "PosterSnapshotCache.bundle/SnapshotBundles"))) {
            File image = new File(bundle, "Snapshot.pks/Resources/Composite.atx");
            if (!image.equals(image.getCanonicalFile()) || !image.isFile()) continue;
            try (InputStream in = Files.newInputStream(image.toPath())) {
                if (in.read() == 'A' && in.read() == 'A' && in.read() == 'P' && in.read() == 'L') return true;
            }
        }
        return false;
    }
}
