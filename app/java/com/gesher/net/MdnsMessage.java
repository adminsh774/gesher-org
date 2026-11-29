/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.net;

import java.io.ByteArrayOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/**
 * Minimal RFC 1035 / RFC 6762 message codec for the NSD resolver. Labels are
 * kept as raw bytes so DNS-SD instance names may contain dots, backslashes and
 * Unicode; TXT RDATA is kept byte-exact. Pure Java so it is host-testable.
 */
public final class MdnsMessage {
    private MdnsMessage() {}

    public static final int TYPE_A = 1;
    public static final int TYPE_PTR = 12;
    public static final int TYPE_TXT = 16;
    public static final int TYPE_AAAA = 28;
    public static final int TYPE_SRV = 33;
    public static final int TYPE_ANY = 255;
    private static final int CLASS_IN = 1;
    private static final int MAX_RECORDS = 8192;

    /** A decoded resource record. Owner and targets are lists of raw labels. */
    public static final class Record {
        public final byte[][] name;
        public final int type;
        public final boolean cacheFlush;
        public final long ttl;
        public final byte[] rdata;
        /** SRV only. */
        public final int priority, weight, port;
        /** SRV and PTR target. */
        public final byte[][] target;

        Record(byte[][] name, int type, boolean cacheFlush, long ttl, byte[] rdata,
                int priority, int weight, int port, byte[][] target) {
            this.name = name; this.type = type; this.cacheFlush = cacheFlush; this.ttl = ttl;
            this.rdata = rdata; this.priority = priority; this.weight = weight; this.port = port;
            this.target = target;
        }
    }

    /** One question: owner labels and type, class IN; the QU bit is set by {@link #query(List, boolean)}. */
    public static final class Question {
        final byte[][] name;
        final int type;
        public Question(byte[][] name, int type) { this.name = name; this.type = type; }
    }

    public static byte[][] labels(String... text) {
        byte[][] out = new byte[text.length][];
        for (int i = 0; i < text.length; i++) out[i] = text[i].getBytes(StandardCharsets.UTF_8);
        return out;
    }

    public static byte[][] concat(byte[][] a, byte[][] b) {
        byte[][] out = Arrays.copyOf(a, a.length + b.length);
        System.arraycopy(b, 0, out, a.length, b.length);
        return out;
    }

    /** DNS name comparison: ASCII case-insensitive per label, other bytes exact. */
    public static boolean sameName(byte[][] a, byte[][] b) {
        if (a == null || b == null || a.length != b.length) return false;
        for (int i = 0; i < a.length; i++) {
            if (a[i].length != b[i].length) return false;
            for (int j = 0; j < a[i].length; j++) {
                if (fold(a[i][j]) != fold(b[i][j])) return false;
            }
        }
        return true;
    }

    private static int fold(byte b) {
        int c = b & 0xff;
        return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
    }

    public static String text(byte[] label) { return new String(label, StandardCharsets.UTF_8); }

    /** Encodes a standard multicast query (ID 0, no flags, QU clear). */
    public static byte[] query(List<Question> questions) {
        return query(questions, false);
    }

    /**
     * Encodes a multicast query; with {@code unicastResponse} every question has the QU
     * bit (RFC 6762 section 5.4): responders answer the querying socket directly.
     */
    public static byte[] query(List<Question> questions, boolean unicastResponse) {
        if (questions.isEmpty() || questions.size() > 0xffff) throw new IllegalArgumentException("questions");
        ByteArrayOutputStream out = new ByteArrayOutputStream(512);
        short16(out, 0); short16(out, 0); short16(out, questions.size());
        short16(out, 0); short16(out, 0); short16(out, 0);
        for (Question q : questions) {
            writeName(out, q.name);
            short16(out, q.type);
            short16(out, unicastResponse ? CLASS_IN | 0x8000 : CLASS_IN);
        }
        return out.toByteArray();
    }

    private static void writeName(ByteArrayOutputStream out, byte[][] name) {
        int total = 1;
        for (byte[] label : name) {
            if (label.length == 0 || label.length > 63) throw new IllegalArgumentException("DNS label length");
            total += label.length + 1;
            out.write(label.length);
            out.write(label, 0, label.length);
        }
        if (total > 255) throw new IllegalArgumentException("DNS name length");
        out.write(0);
    }

    private static void short16(ByteArrayOutputStream out, int value) {
        out.write((value >> 8) & 0xff);
        out.write(value & 0xff);
    }

    /**
     * Decodes the records of an mDNS response. Returns null for anything that is
     * not an ordinary successful response (queries, other opcodes, error
     * responses); throws IllegalArgumentException for malformed messages.
     */
    public static List<Record> parseResponse(byte[] packet) {
        if (packet.length < 12) throw new IllegalArgumentException("short DNS header");
        int flags = u16(packet, 2);
        if ((flags & 0x8000) == 0) return null;          // a query, not a response
        if (((flags >> 11) & 0xf) != 0) return null;      // opcode must be QUERY
        if ((flags & 0xf) != 0) return null;              // rcode must be NOERROR
        int qd = u16(packet, 4);
        int rr = u16(packet, 6) + u16(packet, 8) + u16(packet, 10);
        if (rr > MAX_RECORDS) throw new IllegalArgumentException("too many records");
        int[] pos = {12};
        for (int i = 0; i < qd; i++) {
            readName(packet, pos);
            need(packet, pos[0], 4);
            pos[0] += 4;
        }
        List<Record> records = new ArrayList<>(rr);
        for (int i = 0; i < rr; i++) {
            byte[][] name = readName(packet, pos);
            need(packet, pos[0], 10);
            int type = u16(packet, pos[0]);
            int cls = u16(packet, pos[0] + 2);
            long ttl = ((long) u16(packet, pos[0] + 4) << 16) | u16(packet, pos[0] + 6);
            int length = u16(packet, pos[0] + 8);
            int start = pos[0] + 10;
            need(packet, start, length);
            pos[0] = start + length;
            if ((cls & 0x7fff) != CLASS_IN) continue;
            boolean flush = (cls & 0x8000) != 0;
            byte[] rdata = Arrays.copyOfRange(packet, start, start + length);
            int priority = 0, weight = 0, port = 0;
            byte[][] target = null;
            if (type == TYPE_SRV) {
                if (length < 7) throw new IllegalArgumentException("short SRV");
                priority = u16(packet, start);
                weight = u16(packet, start + 2);
                port = u16(packet, start + 4);
                int[] at = {start + 6};
                target = readName(packet, at);
                if (at[0] != start + length) throw new IllegalArgumentException("SRV length");
            } else if (type == TYPE_PTR) {
                int[] at = {start};
                target = readName(packet, at);
                if (at[0] != start + length) throw new IllegalArgumentException("PTR length");
            } else if (type == TYPE_A && length != 4) {
                throw new IllegalArgumentException("A length");
            } else if (type == TYPE_AAAA && length != 16) {
                throw new IllegalArgumentException("AAAA length");
            }
            records.add(new Record(name, type, flush, ttl, rdata, priority, weight, port, target));
        }
        return records;
    }

    private static byte[][] readName(byte[] packet, int[] pos) {
        List<byte[]> labels = new ArrayList<>();
        int at = pos[0];
        int end = -1;
        int jumps = 0;
        int total = 1;
        while (true) {
            need(packet, at, 1);
            int length = packet[at] & 0xff;
            if (length == 0) { at++; break; }
            if ((length & 0xc0) == 0xc0) {
                need(packet, at, 2);
                int target = ((length & 0x3f) << 8) | (packet[at + 1] & 0xff);
                if (end < 0) end = at + 2;
                if (++jumps > 64 || target >= packet.length) throw new IllegalArgumentException("DNS pointer");
                at = target;
                continue;
            }
            if ((length & 0xc0) != 0) throw new IllegalArgumentException("DNS label type");
            need(packet, at + 1, length);
            total += length + 1;
            if (total > 255) throw new IllegalArgumentException("DNS name length");
            labels.add(Arrays.copyOfRange(packet, at + 1, at + 1 + length));
            at += 1 + length;
        }
        pos[0] = end >= 0 ? end : at;
        return labels.toArray(new byte[0][]);
    }

    private static void need(byte[] packet, int at, int count) {
        if (at < 0 || count < 0 || at + count > packet.length) throw new IllegalArgumentException("truncated DNS message");
    }

    private static int u16(byte[] b, int at) { return ((b[at] & 0xff) << 8) | (b[at + 1] & 0xff); }

    /**
     * Splits TXT RDATA into its character-strings, byte-exact. Zero-length strings
     * (the RFC 6763 empty TXT record) are skipped.
     */
    public static List<byte[]> txtStrings(byte[] rdata) {
        List<byte[]> out = new ArrayList<>();
        int at = 0;
        while (at < rdata.length) {
            int length = rdata[at] & 0xff;
            if (at + 1 + length > rdata.length) throw new IllegalArgumentException("TXT string length");
            if (length > 0) out.add(Arrays.copyOfRange(rdata, at + 1, at + 1 + length));
            at += 1 + length;
        }
        return out;
    }
}
