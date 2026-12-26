// Deterministic Jet4 fixture generator for the Phase 0 parity harness.
//
// Creates clean, Jackcess-authored .mdb files that exercise every type the
// engine is expected to read, plus schema/index/autonumber/delete/long-value
// cases.  Files are regenerated on every parity run, never committed.
//
// Usage: MakeFixtures <output-dir>

import com.healthmarketscience.jackcess.ColumnBuilder;
import com.healthmarketscience.jackcess.DataType;
import com.healthmarketscience.jackcess.Database;
import com.healthmarketscience.jackcess.DatabaseBuilder;
import com.healthmarketscience.jackcess.IndexBuilder;
import com.healthmarketscience.jackcess.Row;
import com.healthmarketscience.jackcess.Table;
import com.healthmarketscience.jackcess.TableBuilder;

import java.io.File;
import java.math.BigDecimal;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.time.LocalDateTime;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

public final class MakeFixtures {

    private static void deleteIfExists(Path p) throws Exception {
        if (Files.exists(p)) Files.delete(p);
        Path tmp = Paths.get(p.toString() + ".tmp");
        if (Files.exists(tmp)) Files.delete(tmp);
    }

    private static Map<String, Object> row(Object... kv) {
        Map<String, Object> m = new LinkedHashMap<>();
        for (int i = 0; i < kv.length; i += 2) m.put((String) kv[i], kv[i + 1]);
        return m;
    }

    private static Database create(Path path) throws Exception {
        deleteIfExists(path);
        return new DatabaseBuilder(path.toFile())
                .setFileFormat(Database.FileFormat.V2000)
                .create();
    }

    private static void makeTypes(Path path) throws Exception {
        try (Database db = create(path)) {
            TableBuilder tb = new TableBuilder("Types")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Bool", DataType.BOOLEAN))
                    .addColumn(new ColumnBuilder("Byte", DataType.BYTE))
                    .addColumn(new ColumnBuilder("Int", DataType.INT))
                    .addColumn(new ColumnBuilder("Long", DataType.LONG))
                    .addColumn(new ColumnBuilder("Money", DataType.MONEY))
                    .addColumn(new ColumnBuilder("Float", DataType.FLOAT))
                    .addColumn(new ColumnBuilder("Double", DataType.DOUBLE))
                    .addColumn(new ColumnBuilder("Dt", DataType.SHORT_DATE_TIME))
                    .addColumn(new ColumnBuilder("Bin", DataType.BINARY).setLength(255))
                    .addColumn(new ColumnBuilder("Txt", DataType.TEXT).setLength(255))
                    .addColumn(new ColumnBuilder("Mem", DataType.MEMO))
                    .addColumn(new ColumnBuilder("Ole", DataType.OLE))
                    .addColumn(new ColumnBuilder("Gu", DataType.GUID))
                    .addColumn(new ColumnBuilder("Num", DataType.NUMERIC).setPrecision(18).setScale(4))
                    .setPrimaryKey("Id");
            Table t = tb.toTable(db);
            t.addRowFromMap(row(
                    "Id", 1,
                    "Bool", true,
                    "Byte", 7,
                    "Int", -1234,
                    "Long", 123456789,
                    "Money", new BigDecimal("-123456789.0123"),
                    "Float", -12.5f,
                    "Double", 1.0e300,
                    "Dt", LocalDateTime.of(2024, 2, 29, 13, 14, 15, 123_000_000),
                    "Bin", new byte[]{0x00, 0x01, 0x7F, (byte) 0x80, (byte) 0xFF},
                    "Txt", "plain ASCII",
                    "Mem", "memo line 1\nmemo line 2\twith tab",
                    "Ole", new byte[]{1, 2, 3, 4, 5},
                    "Gu", "{00112233-4455-6677-8899-aabbccddeeff}",
                    "Num", new BigDecimal("-12345678901234.5678")));
            // Every column null.
            t.addRowFromMap(row("Id", 2));
            // Zero / empty-but-present values.
            t.addRowFromMap(row(
                    "Id", 3,
                    "Bool", false,
                    "Byte", 0,
                    "Int", 0,
                    "Long", 0,
                    "Money", BigDecimal.ZERO,
                    "Float", 0.0f,
                    "Double", 0.0,
                    "Dt", LocalDateTime.of(1899, 12, 30, 0, 0, 0),
                    "Bin", new byte[0],
                    "Txt", "",
                    "Mem", "",
                    "Ole", new byte[0],
                    "Gu", "{00000000-0000-0000-0000-000000000000}",
                    "Num", new BigDecimal("0.0000")));
            // Unicode, accents, control characters, boundary integers.
            t.addRowFromMap(row(
                    "Id", 4,
                    "Bool", true,
                    "Byte", 255,
                    "Int", 32767,
                    "Long", -2147483648,
                    "Money", new BigDecimal("0.0001"),
                    "Float", Float.intBitsToFloat(0x7fc00000), // canonical NaN
                    "Double", Double.longBitsToDouble(0x8000000000000000L), // -0.0
                    "Dt", LocalDateTime.of(1999, 12, 31, 23, 59, 59, 999_000_000),
                    "Bin", new byte[]{(byte) 0xDE, (byte) 0xAD, (byte) 0xBE, (byte) 0xEF},
                    "Txt", "Héllo – 世界 – \u0001\u0002 – back\\slash",
                    "Mem", "emoji 😀 and combining e\u0301 and RTL \u05e9\u05dc\u05d5\u05dd",
                    "Ole", new byte[]{9, 8, 7},
                    "Gu", "{ffffffff-ffff-ffff-ffff-ffffffffffff}",
                    "Num", new BigDecimal("99999999999999.9999")));
            // Long memo / OLE (multiple LVAL pages).
            StringBuilder longText = new StringBuilder();
            for (int i = 0; i < 600; i++) {
                longText.append("segment ").append(i).append(": abcdefghijklmnopqrstuvwxyz\n");
            }
            byte[] longOle = new byte[9000];
            for (int i = 0; i < longOle.length; i++) longOle[i] = (byte) (i * 31 + 7);
            t.addRowFromMap(row(
                    "Id", 5,
                    "Mem", longText.toString(),
                    "Ole", longOle));
        }
    }

    // Phase 2 type matrix: every Jet4-authorable value type at its boundaries.
    // NUMERIC appears at several scales because Jet4 stores the scale in the
    // column and the writer must not normalise it away.  GUIDs, binary
    // lengths spanning the 8-byte segment boundary, and text with trailing
    // spaces and surrogate pairs are included because those are the cases
    // most likely to be silently mangled by a value layer that only handles
    // the happy path.
    private static void makeTypeMatrix(Path path) throws Exception {
        try (Database db = create(path)) {
            Table t = new TableBuilder("Matrix")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Mny", DataType.MONEY))
                    .addColumn(new ColumnBuilder("Num0", DataType.NUMERIC)
                            .setPrecision(28).setScale(0))
                    .addColumn(new ColumnBuilder("Num4", DataType.NUMERIC)
                            .setPrecision(28).setScale(4))
                    .addColumn(new ColumnBuilder("Num10", DataType.NUMERIC)
                            .setPrecision(28).setScale(10))
                    .addColumn(new ColumnBuilder("Txt", DataType.TEXT).setLength(255))
                    .addColumn(new ColumnBuilder("TxtShort", DataType.TEXT).setLength(20))
                    .addColumn(new ColumnBuilder("Bin", DataType.BINARY).setLength(255))
                    .addColumn(new ColumnBuilder("Gu", DataType.GUID))
                    .addColumn(new ColumnBuilder("Dt", DataType.SHORT_DATE_TIME))
                    .addColumn(new ColumnBuilder("Byt", DataType.BYTE))
                    .addColumn(new ColumnBuilder("I16", DataType.INT))
                    .addColumn(new ColumnBuilder("I32", DataType.LONG))
                    .addColumn(new ColumnBuilder("Bool", DataType.BOOLEAN))
                    .addColumn(new ColumnBuilder("F32", DataType.FLOAT))
                    .addColumn(new ColumnBuilder("F64", DataType.DOUBLE))
                    .addColumn(new ColumnBuilder("Mem", DataType.MEMO))
                    .setPrimaryKey("Id")
                    .toTable(db);

            // 1. everything null except the key.
            t.addRowFromMap(row("Id", 1L));

            // 2. present zero / empty values, which must stay distinct from null.
            t.addRowFromMap(row(
                    "Id", 2L,
                    "Mny", BigDecimal.ZERO,
                    "Num0", new BigDecimal("0"),
                    "Num4", new BigDecimal("0.0000"),
                    "Num10", new BigDecimal("0.0000000000"),
                    "Txt", "",
                    "TxtShort", "",
                    "Bin", new byte[0],
                    "Gu", "{00000000-0000-0000-0000-000000000000}",
                    "Dt", LocalDateTime.of(1899, 12, 30, 0, 0, 0),
                    "Byt", 0,
                    "I16", 0,
                    "I32", 0,
                    "Bool", false,
                    "F32", 0.0f,
                    "F64", 0.0,
                    "Mem", ""));

            // 3. boundaries and text that must not be trimmed or re-encoded.
            t.addRowFromMap(row(
                    "Id", 3L,
                    "Mny", new BigDecimal("-922337203685477.5808"),
                    "Num0", new BigDecimal("-1234567890123456789012345678"),
                    "Num4", new BigDecimal("-123456789012345678901234.5678"),
                    "Num10", new BigDecimal("0.0000000001"),
                    "Txt", "abc   ",
                    "TxtShort", "0123456789",
                    "Bin", new byte[]{0, 1, 2, 3, 4, 5, 6, 7, 8},
                    "Gu", "{ffffffff-ffff-ffff-ffff-ffffffffffff}",
                    "Dt", LocalDateTime.of(1999, 12, 31, 23, 59, 59, 999_000_000),
                    "Byt", 255,
                    "I16", -32768,
                    "I32", -2147483648,
                    "Bool", true,
                    "F32", -4905345.5f,
                    "F64", -1.5e-300,
                    "Mem", "memo\twith\ncontrols \u0001\u0002"));

            // 4. Unicode, surrogate pairs, and binary lengths around the
            //    8-byte index segment boundary.
            byte[] bin17 = new byte[17];
            for (int i = 0; i < bin17.length; i++) bin17[i] = (byte) (i * 13 + 1);
            t.addRowFromMap(row(
                    "Id", 4L,
                    "Mny", new BigDecimal("922337203685477.5807"),
                    "Num0", new BigDecimal("1234567890123456789012345678"),
                    "Num4", new BigDecimal("123456789012345678901234.5678"),
                    "Num10", new BigDecimal("999999999999999999.9999999999"),
                    "Txt", "Héllo – 世界 – 😀 – trailing   ",
                    "TxtShort", "Ωδ",
                    "Bin", bin17,
                    "Gu", "{00112233-4455-6677-8899-aabbccddeeff}",
                    "Dt", LocalDateTime.of(2024, 2, 29, 13, 14, 15, 123_000_000),
                    "Byt", 128,
                    "I16", 32767,
                    "I32", 2147483647,
                    "Bool", true,
                    "F32", 3.4028235e38f,
                    "F64", 1.0e300,
                    "Mem", "emoji 😀 and combining e\u0301 and RTL \u05e9\u05dc\u05d5\u05dd"));
        }
    }

    private static void makeSchema(Path path) throws Exception {
        try (Database db = create(path)) {
            Table indexed = new TableBuilder("Indexed")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Name", DataType.TEXT).setLength(100))
                    .addColumn(new ColumnBuilder("Code", DataType.TEXT).setLength(40))
                    .addColumn(new ColumnBuilder("Score", DataType.DOUBLE))
                    .addColumn(new ColumnBuilder("Note", DataType.MEMO))
                    .addIndex(new IndexBuilder("PRIMARY").addColumns("Id").setPrimaryKey())
                    .addIndex(new IndexBuilder("UQ_Code").addColumns("Code").setUnique())
                    .addIndex(new IndexBuilder("IX_Name").addColumns("Name"))
                    .addIndex(new IndexBuilder("IX_Desc").addColumns(false, "Name"))
                    .addIndex(new IndexBuilder("IX_Composite")
                            .addColumns("Score").addColumns(false, "Name"))
                    .toTable(db);

            String[] names = {
                    "alpha", "Alpha", "álpha", "Zulu", "zulu", "beta",
                    "beta ", "  beta", "gamma", "Gamma", "δ", "Ω"
            };
            for (int i = 0; i < names.length; i++) {
                indexed.addRow(
                        (long) i,
                        names[i],
                        String.format("C%03d", i),
                        (double) ((i % 4) * 10),
                        i % 3 == 0 ? "note for " + i : null);
            }

            Table auto = new TableBuilder("Auto")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG).setAutoNumber(true))
                    .addColumn(new ColumnBuilder("Label", DataType.TEXT).setLength(50))
                    .setPrimaryKey("Id")
                    .toTable(db);
            auto.addRow(null, "first");
            auto.addRow(null, "second");
            auto.addRow(null, "third");

            new TableBuilder("Empty")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Note", DataType.TEXT).setLength(50))
                    .setPrimaryKey("Id")
                    .toTable(db);

            Table deleted = new TableBuilder("Deleted")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Label", DataType.TEXT).setLength(50))
                    .setPrimaryKey("Id")
                    .toTable(db);
            for (int i = 0; i < 10; i++) deleted.addRow((long) i, "row " + i);
            List<Row> victims = new ArrayList<>();
            int seen = 0;
            for (Row r : deleted) {
                if (seen % 3 == 1) victims.add(r);
                seen++;
            }
            for (Row r : victims) deleted.deleteRow(r);
        }
    }

    // A row whose data lives on another page: the header slot holds a 4-byte
    // {row, page:u24} pointer with the 0x4000 flag, and the target row holds
    // the real body.  Jackcess never authors overflow rows itself (addRow
    // rejects >4060-byte rows), so build the layout from a normal row.
    private static void makeOverflow(Path path) throws Exception {
        try (Database db = create(path)) {
            Table t = new TableBuilder("Overflow")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Text", DataType.TEXT).setLength(100))
                    .setPrimaryKey("Id")
                    .toTable(db);
            t.addRow(1L, "overflow-row");
        }

        final int pageSize = 4096;
        byte[] in = Files.readAllBytes(path);
        final int pageCount = in.length / pageSize;

        // The fixture is created on a blank template, so the table's TDEF is
        // the highest-numbered table-definition page, and its data page is the
        // 0x01 page that points at that TDEF.
        int tdef = -1;
        for (int p = 2; p < pageCount; p++) {
            if ((in[p * pageSize] & 0xFF) == 0x02) tdef = p;
        }
        if (tdef < 0) throw new IllegalStateException("Overflow TDEF not found");

        int srcPage = -1;
        for (int p = 3; p < pageCount; p++) {
            final int off = p * pageSize;
            if ((in[off] & 0xFF) != 0x01) continue;
            if (readIntLE(in, off + 4) != tdef) continue;
            if (readShortLE(in, off + 12) != 1) continue;
            srcPage = p;
            break;
        }
        if (srcPage < 0) throw new IllegalStateException("no overflow source page");

        final int src = srcPage * pageSize;
        final int slot = readShortLE(in, src + 14);
        if ((slot & 0x8000) != 0) throw new IllegalStateException("source row is deleted");
        final int start = slot & 0x1FFF;
        final int len = pageSize - start;

        byte[] out = Arrays.copyOf(in, in.length + pageSize);
        final int dstPage = pageCount;
        final int dst = dstPage * pageSize;
        out[dst] = 0x01;
        out[dst + 1] = 0x01;
        putShortLE(out, dst + 2, pageSize - len - 16); // free space
        putIntLE(out, dst + 4, tdef);
        putShortLE(out, dst + 12, 1);
        putShortLE(out, dst + 14, pageSize - len);
        System.arraycopy(out, src + start, out, dst + (pageSize - len), len);

        // Replace the source body with the pointer and set the overflow flag.
        out[src + start] = 0; // target row 0
        out[src + start + 1] = (byte) (dstPage & 0xFF);
        out[src + start + 2] = (byte) ((dstPage >> 8) & 0xFF);
        out[src + start + 3] = (byte) ((dstPage >> 16) & 0xFF);
        putShortLE(out, src + 14, (start & 0x1FFF) | 0x4000);
        putShortLE(out, src + 2, start - (14 + 2));

        Files.write(path, out);
    }

    private static int readShortLE(byte[] b, int off) {
        return (b[off] & 0xFF) | ((b[off + 1] & 0xFF) << 8);
    }

    private static int readIntLE(byte[] b, int off) {
        return (b[off] & 0xFF) | ((b[off + 1] & 0xFF) << 8) |
               ((b[off + 2] & 0xFF) << 16) | ((b[off + 3] & 0xFF) << 24);
    }

    private static void putShortLE(byte[] b, int off, int v) {
        b[off] = (byte) (v & 0xFF);
        b[off + 1] = (byte) ((v >> 8) & 0xFF);
    }

    private static void putIntLE(byte[] b, int off, int v) {
        b[off] = (byte) (v & 0xFF);
        b[off + 1] = (byte) ((v >> 8) & 0xFF);
        b[off + 2] = (byte) ((v >> 16) & 0xFF);
        b[off + 3] = (byte) ((v >> 24) & 0xFF);
    }

    private static void makeCorrupt(Path fixtureDir, Path types) throws Exception {        byte[] original = Files.readAllBytes(types);
        // Truncated file: keep the header and catalog TDEF, drop the catalog
        // data page so open() must report a defined error instead of silently
        // returning an empty database.
        int page = 4096;
        int keep = 2 * page;
        byte[] truncated = new byte[keep];
        System.arraycopy(original, 0, truncated, 0, truncated.length);
        Files.write(fixtureDir.resolve("corrupt-truncated.mdb"), truncated);

        // Unknown page type on the catalog TDEF page.
        byte[] bad = original.clone();
        bad[2 * page] = (byte) 0x7F;
        Files.write(fixtureDir.resolve("corrupt-bad-page.mdb"), bad);

        // Corrupt the header signature.
        byte[] sig = original.clone();
        System.arraycopy("NotAJetDatabase!".getBytes(StandardCharsets.US_ASCII), 0, sig, 4, 16);
        Files.write(fixtureDir.resolve("corrupt-signature.mdb"), sig);
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 1) {
            System.err.println("usage: MakeFixtures <output-dir>");
            System.exit(2);
        }
        Path dir = Paths.get(args[0]);
        Files.createDirectories(dir);
        Path types = dir.resolve("types.mdb");
        makeTypes(types);
        makeTypeMatrix(dir.resolve("matrix.mdb"));
        makeSchema(dir.resolve("schema.mdb"));
        makeOverflow(dir.resolve("overflow.mdb"));
        makeCorrupt(dir, types);
        System.out.println("fixtures written to " + dir.toAbsolutePath());
    }
}
