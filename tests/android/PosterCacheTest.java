// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Comparator;
import java.util.stream.Stream;

public final class PosterCacheTest {
    private static Path cache(Path dir, String type) throws Exception {
        Path db = dir.resolve("id/versions/0/scratch/SnapshotCache.cachedb");
        Path resources = db.resolve("PosterSnapshotCache.bundle/SnapshotBundles/id/Snapshot.pks/Resources");
        Files.createDirectories(resources);
        Files.write(resources.resolve("Composite.atx"), type.getBytes("US-ASCII"));
        return db;
    }

    public static void main(String[] args) throws Exception {
        Path root = Files.createTempDirectory("poster-cache");
        try {
            Path ext = root.resolve("private/var/mobile/Library/Application Support/"
                    + "PRBPosterExtensionDataStore/61/Extensions");
            Path mercury = ext.resolve("com.apple.MercuryPoster");
            Path gallery = cache(mercury.resolve("descriptors"), "AAPL");
            Path current = cache(mercury.resolve("configurations"), "AAPL");
            Path other = cache(ext.resolve("other/descriptors"), "AAPL");
            Path png = cache(ext.resolve("com.apple.WallpaperKit.CollectionsPoster/descriptors"), "PNG");
            Path settings = Files.createFile(current.getParent().getParent().resolve("settings"));
            Files.createSymbolicLink(mercury.resolve("descriptors/link"), ext.resolve("other/descriptors/id"));
            PosterCache.refresh(root.toFile());
            if (Files.exists(gallery) || Files.exists(current) || !Files.exists(other)
                    || !Files.exists(settings) || !Files.exists(png)) throw new AssertionError("cache scope");
            cache(mercury.resolve("descriptors"), "PNG");
            PosterCache.refresh(root.toFile());
            if (!Files.exists(gallery) || !Files.exists(gallery.resolveSibling("SnapshotCache.before-png")))
                throw new AssertionError("second boot");
            // Switching to a build that still writes ATX can recreate the cache
            // even when a previous upgrade has already made a backup.
            Path original = current.resolveSibling("SnapshotCache.before-png");
            Path marker = Files.createFile(original.resolve("original"));
            Path retry = current.resolveSibling("SnapshotCache.before-png-2");
            cache(mercury.resolve("configurations"), "AAPL-again");
            PosterCache.refresh(root.toFile());
            if (Files.exists(current) || !Files.isDirectory(retry) || !Files.exists(marker)
                    || !Files.exists(settings) || !Files.exists(other) || !Files.exists(gallery))
                throw new AssertionError("ATX regenerated after migration");
            cache(mercury.resolve("configurations"), "PNG");
            PosterCache.refresh(root.toFile());
            if (!Files.exists(current) || !Files.exists(marker) || !Files.exists(retry)
                    || Files.exists(current.resolveSibling("SnapshotCache.before-png-3")))
                throw new AssertionError("PNG remains active");
        } finally {
            try (Stream<Path> paths = Files.walk(root)) {
                for (Path path : paths.sorted(Comparator.reverseOrder()).toArray(Path[]::new)) Files.delete(path);
            }
        }
    }
}
