// Deterministic long-value fixture (Phase 5).
//
// Jackcess-authored MEMO/OLE cases: empty vs null, inline boundary,
// single-page, chained, deep chains, unicode, embedded NULs, and a run of
// same-size memos that Jackcess packs onto shared LVAL pages.
//
// Usage: MakeLvalFixtures <output.mdb>

import com.healthmarketscience.jackcess.ColumnBuilder;
import com.healthmarketscience.jackcess.DataType;
import com.healthmarketscience.jackcess.Database;
import com.healthmarketscience.jackcess.DatabaseBuilder;
import com.healthmarketscience.jackcess.IndexBuilder;
import com.healthmarketscience.jackcess.Table;
import com.healthmarketscience.jackcess.TableBuilder;

import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;

public final class MakeLvalFixtures {

    private static String repeat(String s, int n) {
        StringBuilder sb = new StringBuilder(s.length() * n);
        for (int i = 0; i < n; i++) sb.append(s);
        return sb.toString();
    }

    private static byte[] pattern(int n, int mul) {
        byte[] b = new byte[n];
        for (int i = 0; i < n; i++) b[i] = (byte) ((i * mul) & 0xFF);
        return b;
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 1) {
            System.err.println("usage: MakeLvalFixtures <output.mdb>");
            System.exit(2);
        }
        Path path = Paths.get(args[0]);
        if (Files.exists(path)) Files.delete(path);
        Path tmp = Paths.get(path.toString() + ".tmp");
        if (Files.exists(tmp)) Files.delete(tmp);

        try (Database db = new DatabaseBuilder(path.toFile())
                .setFileFormat(Database.FileFormat.V2000)
                .create()) {

            Table memo = new TableBuilder("T_memo")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Memo", DataType.MEMO))
                    .addColumn(new ColumnBuilder("Ole", DataType.OLE))
                    .addIndex(new IndexBuilder("IX_Id").addColumns("Id").setUnique())
                    .toTable(db);

            memo.addRow(1L, "", new byte[0]);
            memo.addRow(2L, null, null);
            memo.addRow(3L, "x", new byte[]{0});
            memo.addRow(4L, repeat("a", 40), pattern(100, 7));
            memo.addRow(5L, repeat("Héllo世界😀", 120), pattern(255, 3));
            memo.addRow(6L, repeat("b", 3000), null);
            memo.addRow(7L, repeat("0123456789", 10000), pattern(5000, 31));
            memo.addRow(8L, "ole-row", pattern(9000, 17));
            memo.addRow(9L, "a\u0000b\u0000" + repeat("c", 100), null);
            for (long id = 20; id <= 29; id++) {
                memo.addRow(id, repeat("p", 199) + (char) ('0' + (id - 20)), null);
            }

            Table small = new TableBuilder("T_small")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Memo", DataType.MEMO))
                    .toTable(db);
            small.addRow(1L, repeat("s", 100));
            small.addRow(2L, repeat("t", 200));
        }
        System.out.println("MakeLvalFixtures OK " + args[0]);
    }
}
