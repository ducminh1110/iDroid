// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.DataInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/** Single-range responses used to read the archive and its members. */
final class FirmwareRange {
    private static final Pattern RANGE = Pattern.compile("bytes +([0-9]+)-([0-9]+)/([0-9]+|\\*)",
            Pattern.CASE_INSENSITIVE);

    // A different archive is a permanent error. A missing or misplaced range can be retried.
    static boolean sameArchive(String header, long size, long from, long to) throws IOException {
        Matcher range = RANGE.matcher(header == null ? "" : header.trim());
        if (!range.matches()) throw new IOException("invalid firmware Content-Range");
        try {
            if (!"*".equals(range.group(3)) && Long.parseLong(range.group(3)) != size) return false;
            // A negative 'from' requests the tail, e.g. bytes=-65536.
            long first = from < 0 ? size + from : from;
            long last = from < 0 ? size - 1 : to;
            if (Long.parseLong(range.group(1)) != first || Long.parseLong(range.group(2)) != last)
                throw new IOException("unexpected firmware byte range");
            return true;
        } catch (NumberFormatException e) {
            throw new IOException("invalid firmware Content-Range", e);
        }
    }

    // Only for fixed-size archive metadata. A short read must reach the network retry
    // path before the ZIP parser can mistake it for a malformed archive.
    static byte[] metadata(InputStream in, int count) throws IOException {
        byte[] data = new byte[count];
        new DataInputStream(in).readFully(data);
        return data;
    }
}
