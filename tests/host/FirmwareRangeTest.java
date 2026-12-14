// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.util.Arrays;

public final class FirmwareRangeTest {
    private static final long SIZE = 11000000000L;

    private static void retry(String header) throws IOException {
        try {
            FirmwareRange.sameArchive(header, SIZE, 50, 79);
            throw new AssertionError(header);
        } catch (IOException expected) { }
    }

    public static void main(String[] args) throws Exception {
        if (!FirmwareRange.sameArchive("bytes 10999934464-10999999999/11000000000", SIZE, -65536, -1)
                || !FirmwareRange.sameArchive("Bytes 50-79/*", SIZE, 50, 79)
                || !FirmwareRange.sameArchive("bytes 50-79/11000000000", SIZE, 50, 79)
                || FirmwareRange.sameArchive("bytes 50-79/12000000000", SIZE, 50, 79))
            throw new AssertionError("archive length or range");
        retry(null);
        retry("bytes 51-80/11000000000");
        retry("bytes 50-78/11000000000");
        retry("bytes 50-79/unknown");
        retry("bytes 50-79/99999999999999999999");

        byte[] header = new byte[30];
        header[29] = 7;
        if (!Arrays.equals(header, FirmwareRange.metadata(new ByteArrayInputStream(header), 30)))
            throw new AssertionError("complete local header");
        try {
            FirmwareRange.metadata(new ByteArrayInputStream(header, 0, 29), 30);
            throw new AssertionError("truncated local header");
        } catch (EOFException expected) { }
        System.out.println("FirmwareRangeTest passed");
    }
}
