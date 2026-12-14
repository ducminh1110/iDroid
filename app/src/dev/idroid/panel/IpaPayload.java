// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.HashMap;
import java.util.Map;
import javax.xml.parsers.DocumentBuilder;
import javax.xml.parsers.DocumentBuilderFactory;
import org.w3c.dom.Document;
import org.w3c.dom.Element;
import org.w3c.dom.Node;
import org.xml.sax.InputSource;

/**
 * The app an unpacked IPA holds, checked before iOS is asked to install it.
 *
 * The daemon that installs (guest/installer/idroid-installd.m, installEntry) refuses the same
 * things, but only after the whole IPA has been copied into the inbox: a stream that ended early,
 * or an archive whose Payload/ holds the app without the files that make it one, is published as
 * a finished job and fails in iOS. Saying so here fails the job in the panel instead, and the
 * reasons are the daemon's own words, so the install history localizes them the same way.
 */
final class IpaPayload {
    static final String ONE_APP = "The IPA file does not have one app in it.";
    static final String BAD_INFO = "Its Info.plist cannot be read (it is not a property list).";
    static final String NO_NAMES = "Its Info.plist has no bundle identifier or executable.";
    static final String NO_EXECUTABLE = "Its executable is missing.";
    private static final long MAX_INFO = 16L << 20;

    private IpaPayload() { }

    /**
     * macOS's ._NAME beside NAME: the extended attributes of NAME, not a file of the app.
     *
     * The installer leaves those out of what it publishes (Installer.extract), because the daemon
     * counts every entry of Payload/ whose extension is app: Payload/._Name.app is a second app to
     * it, and the install fails. scripts/install-ipa.sh leaves them out the same way.
     */
    static boolean sidecar(String name) {
        int end = name.endsWith("/") ? name.length() - 1 : name.length();
        int slash = name.lastIndexOf('/', end - 1);
        return name.startsWith("._", slash + 1);
    }

    /** What the daemon would say about the app in `staging`, or null when it can install it. */
    static String check(File staging) {
        File payload = new File(staging, "Payload");
        String[] names = payload.list();
        if (names == null) return ONE_APP;
        File app = null;
        int apps = 0;
        for (String name : names) {
            if (!name.endsWith(".app")) continue;
            if (++apps > 1) return ONE_APP;
            app = new File(payload, name);
        }
        if (apps != 1 || app == null || !app.isDirectory()) return ONE_APP;
        File plist = new File(app, "Info.plist");
        if (!plist.isFile() || plist.length() == 0 || plist.length() > MAX_INFO) return BAD_INFO;
        Map<String, String> info;
        try {
            info = read(Files.readAllBytes(plist.toPath()));
        } catch (IOException | RuntimeException unreadable) {
            return BAD_INFO;
        }
        if (info == null) return BAD_INFO;
        String bundle = info.get("CFBundleIdentifier"), exe = info.get("CFBundleExecutable");
        if (bundle == null || bundle.isEmpty()) return NO_NAMES;
        // The daemon builds the executable's path from this name: it has to be a name.
        if (exe == null || exe.isEmpty() || exe.equals(".") || exe.equals("..") || exe.indexOf('/') >= 0)
            return NO_NAMES;
        File binary = new File(app, exe);
        if (!binary.isFile() || binary.length() == 0) return NO_EXECUTABLE;
        return null;
    }

    /** The top-level dictionary of a property list, in either of the two formats. */
    private static Map<String, String> read(byte[] data) {
        byte[] binary = {'b', 'p', 'l', 'i', 's', 't', '0', '0'};
        boolean binaryFormat = data.length > binary.length;
        for (int i = 0; binaryFormat && i < binary.length; i++) binaryFormat = data[i] == binary[i];
        return binaryFormat ? binary(data) : xml(data);
    }

    /** Only the strings of the top-level dictionary are wanted: the rest is skipped by reference. */
    private static Map<String, String> xml(byte[] data) {
        try {
            DocumentBuilderFactory factory = DocumentBuilderFactory.newInstance();
            factory.setExpandEntityReferences(false);
            feature(factory, "http://xml.org/sax/features/external-general-entities", false);
            feature(factory, "http://xml.org/sax/features/external-parameter-entities", false);
            DocumentBuilder builder = factory.newDocumentBuilder();
            // Every real Info.plist declares Apple's DTD; none needs what it points at.
            builder.setEntityResolver((id, system) -> new InputSource(new ByteArrayInputStream(new byte[0])));
            builder.setErrorHandler(new org.xml.sax.helpers.DefaultHandler() {
                @Override public void fatalError(org.xml.sax.SAXParseException e) throws org.xml.sax.SAXException {
                    throw e;
                }
            });
            Document document = builder.parse(new ByteArrayInputStream(data));
            Element dict = dictionary(document.getDocumentElement());
            if (dict == null) return null;
            Map<String, String> values = new HashMap<>();
            String key = null;
            for (Node n = dict.getFirstChild(); n != null; n = n.getNextSibling()) {
                if (n.getNodeType() != Node.ELEMENT_NODE) continue;
                Element e = (Element) n;
                if (e.getTagName().equals("key")) {
                    // Two keys in a row: the first has no value, so this is not a property list.
                    if (key != null) return null;
                    key = e.getTextContent();
                } else {
                    if (key == null) return null;  // a value with no key
                    if (e.getTagName().equals("string")) values.put(key, e.getTextContent());
                    key = null;
                }
            }
            if (key != null) return null;  // a key left without a value
            return values;
        } catch (Exception unreadable) {
            return null;  // not a property list this parser takes, or not one at all
        }
    }

    private static void feature(DocumentBuilderFactory factory, String name, boolean value) {
        try {
            factory.setFeature(name, value);
        } catch (Exception unknown) {
            // Parsers differ in which of these they know; the resolver above still refuses entities.
        }
    }

    private static Element dictionary(Element root) {
        if (root == null) return null;
        Element top = root;
        if (root.getTagName().equals("plist")) {
            for (Node n = root.getFirstChild(); n != null; n = n.getNextSibling()) {
                if (n.getNodeType() == Node.ELEMENT_NODE) { top = (Element) n; break; }
            }
        }
        return top.getTagName().equals("dict") ? top : null;
    }

    /** bplist00: an offset table in the trailer, then objects by reference. */
    private static Map<String, String> binary(byte[] data) {
        int trailer = data.length - 32;
        if (trailer < 8) return null;
        int offsetSize = data[trailer + 6] & 0xff, refSize = data[trailer + 7] & 0xff;
        if (offsetSize < 1 || offsetSize > 8 || refSize < 1 || refSize > 8) return null;
        long objects = unsigned(data, trailer + 8, 8), top = unsigned(data, trailer + 16, 8),
                table = unsigned(data, trailer + 24, 8);
        // The offset table ends where the trailer begins, and holds one entry per object.
        if (objects < 1 || top < 0 || top >= objects || table < 8 || table > trailer) return null;
        if (objects > (trailer - table) / offsetSize) return null;
        long start = position(data, table, offsetSize, top);
        if (start < 0) return null;
        int marker = data[(int) start] & 0xff;
        if ((marker & 0xf0) != 0xd0) return null;
        int[] next = new int[1];
        long count = length(data, marker, (int) start + 1, next);
        if (count < 0 || next[0] < 0 || count > (trailer - next[0]) / refSize / 2) return null;
        int keys = next[0], values = keys + (int) count * refSize;
        Map<String, String> out = new HashMap<>();
        for (int i = 0; i < count; i++) {
            long keyRef = unsigned(data, keys + i * refSize, refSize);
            long valueRef = unsigned(data, values + i * refSize, refSize);
            // A reference outside the object count makes the whole list unreadable, not just a pair.
            if (keyRef < 0 || keyRef >= objects || valueRef < 0 || valueRef >= objects) return null;
            long keyAt = position(data, table, offsetSize, keyRef);
            if (keyAt < 0) return null;  // the offset table names no object for this key
            String key = string(data, table, keyAt);
            if (key == null) return null;  // keys are strings, and this one is not one
            long valueAt = position(data, table, offsetSize, valueRef);
            if (valueAt < 0) return null;  // the table names no object for this value either
            int valueMarker = data[(int) valueAt] & 0xff, type = valueMarker & 0xf0;
            // A value that is a well-formed object of another type (a bool, a number, an array)
            // is a valid property list, and is not wanted here.
            if (type != 0x50 && type != 0x60) continue;
            String value = string(data, table, valueAt);
            if (value == null) return null;  // a string whose length or bytes run past the objects
            out.put(key, value);
        }
        return out;
    }

    /** Where object `ref` starts, or -1 when the offset table gives no object of the region. */
    private static long position(byte[] data, long table, int offsetSize, long ref) {
        if (ref < 0) return -1;
        long at = table + ref * offsetSize;
        if (at < 0 || at + offsetSize > data.length) return -1;
        long pos = unsigned(data, (int) at, offsetSize);
        return pos >= 8 && pos < table ? pos : -1;
    }

    /** The string at `pos`, or null when it is not one or its bytes run past the objects. */
    private static String string(byte[] data, long table, long pos) {
        int marker = data[(int) pos] & 0xff, type = marker & 0xf0;
        if (type != 0x50 && type != 0x60) return null;
        int[] next = new int[1];
        long length = length(data, marker, (int) pos + 1, next);
        if (length < 0) return null;
        long bytes = type == 0x60 ? length * 2 : length;
        if (next[0] < 0 || bytes > table - next[0]) return null;
        return new String(data, next[0], (int) bytes,
                type == 0x60 ? StandardCharsets.UTF_16BE : StandardCharsets.US_ASCII);
    }

    /** A count: the marker's low nibble, or the integer object that 0xf points at. */
    private static long length(byte[] data, int marker, int pos, int[] next) {
        int n = marker & 0x0f;
        if (n != 0x0f) { next[0] = pos; return n; }
        if (pos >= data.length) return -1;
        int extended = data[pos] & 0xff, power = extended & 0x0f;
        if ((extended & 0xf0) != 0x10 || power > 3) return -1;
        int width = 1 << power;
        long value = unsigned(data, pos + 1, width);
        next[0] = pos + 1 + width;
        return value;
    }

    private static long unsigned(byte[] data, int pos, int size) {
        if (pos < 0 || size < 1 || size > 8 || pos + size > data.length) return -1;
        long value = 0;
        for (int i = 0; i < size; i++) value = (value << 8) | (data[pos + i] & 0xffL);
        return value;
    }
}
