// Deterministic adversarial index fixture (Phase 4).
//
// Jackcess-authored databases exercising: long equal-key runs split across
// leaves, descending and composite indexes, prefix finds, multiple NULLs in
// a unique index, trailing-space text keys, keys truncated at 510 bytes,
// and a multi-thousand-row index forcing several tree levels.
//
// Usage: MakeIndexFixtures <output.mdb>

import com.healthmarketscience.jackcess.ColumnBuilder;
import com.healthmarketscience.jackcess.DataType;
import com.healthmarketscience.jackcess.Database;
import com.healthmarketscience.jackcess.DatabaseBuilder;
import com.healthmarketscience.jackcess.IndexBuilder;
import com.healthmarketscience.jackcess.Table;
import com.healthmarketscience.jackcess.TableBuilder;

import java.io.File;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;

public final class MakeIndexFixtures {

    private static String repeat(char c, int n) {
        StringBuilder sb = new StringBuilder(n);
        for (int i = 0; i < n; i++) sb.append(c);
        return sb.toString();
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 1) {
            System.err.println("usage: MakeIndexFixtures <output.mdb>");
            System.exit(2);
        }
        Path path = Paths.get(args[0]);
        if (Files.exists(path)) Files.delete(path);
        Path tmp = Paths.get(path.toString() + ".tmp");
        if (Files.exists(tmp)) Files.delete(tmp);

        try (Database db = new DatabaseBuilder(path.toFile())
                .setFileFormat(Database.FileFormat.V2000)
                .create()) {

            // Long equal-key run (forces leaf splits with duplicate keys)
            // plus NULL names, a descending index, and a unique VAL index.
            Table eq = new TableBuilder("T_eq")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Name", DataType.TEXT).setLength(20))
                    .addColumn(new ColumnBuilder("Val", DataType.LONG))
                    .addIndex(new IndexBuilder("IX_Name").addColumns("Name"))
                    .addIndex(new IndexBuilder("IX_NameDesc").addColumns(false, "Name"))
                    .addIndex(new IndexBuilder("UQ_Val").addColumns("Val").setUnique())
                    .toTable(db);
            for (long i = 0; i < 130; i++) eq.addRow(i, "same", i);
            for (long i = 0; i < 5; i++) eq.addRow(1000L + i, null, 1000L + i);

            // Composite (Grp ASC, Score DESC) with dup prefixes and NULLs.
            Table mix = new TableBuilder("T_mix")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Grp", DataType.TEXT).setLength(10))
                    .addColumn(new ColumnBuilder("Score", DataType.LONG))
                    .addIndex(new IndexBuilder("IX_Mix")
                                      .addColumns("Grp").addColumns(false, "Score"))
                    .toTable(db);
            mix.addRow(1L, "b", 2L);
            mix.addRow(2L, "a", 5L);
            mix.addRow(3L, "a", 3L);
            mix.addRow(4L, "a", 5L);
            mix.addRow(5L, "b", 1L);
            mix.addRow(6L, null, 9L);
            mix.addRow(7L, "a", null);

            // Unique text index with multiple NULLs (allowed by Access).
            Table uniq = new TableBuilder("T_uniq")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Code", DataType.TEXT).setLength(20))
                    .addIndex(new IndexBuilder("UQ_Code").addColumns("Code").setUnique())
                    .toTable(db);
            uniq.addRow(1L, null);
            uniq.addRow(2L, null);
            uniq.addRow(3L, null);
            uniq.addRow(4L, "alpha");
            uniq.addRow(5L, "beta");

            // Trailing-space / case / empty text keys, non-unique.
            Table trail = new TableBuilder("T_trail")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Txt", DataType.TEXT).setLength(20))
                    .addIndex(new IndexBuilder("IX_Txt").addColumns("Txt"))
                    .toTable(db);
            trail.addRow(1L, "a");
            trail.addRow(2L, "a ");
            trail.addRow(3L, "a  ");
            trail.addRow(4L, "A");
            trail.addRow(5L, " a");
            trail.addRow(6L, "");

            // Composite keys exceeding the 510-byte truncation limit.
            // B1 and B3 differ only in the final character, which the
            // truncation digest excludes: their stored keys are identical.
            String a255 = repeat('a', 255);
            String b1 = "b" + repeat('a', 254);
            String b2 = "c" + repeat('a', 254);
            String b3 = "b" + repeat('a', 253) + "z";
            Table lng = new TableBuilder("T_long")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("A", DataType.TEXT).setLength(510))
                    .addColumn(new ColumnBuilder("B", DataType.TEXT).setLength(510))
                    .addIndex(new IndexBuilder("IX_AB").addColumns("A").addColumns("B"))
                    .toTable(db);
            lng.addRow(1L, a255, b1);
            lng.addRow(2L, a255, b2);
            lng.addRow(3L, a255, b3);
            lng.addRow(4L, repeat('b', 255), b1);

            // 3000-row permutation index: several tree levels, dense seeks.
            Table bulk = new TableBuilder("T_bulk")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Val", DataType.LONG))
                    .addIndex(new IndexBuilder("IX_Id").addColumns("Id"))
                    .toTable(db);
            for (long i = 0; i < 3000; i++) {
                bulk.addRow((i * 7919L) % 3000L, i);
            }
        }
        System.out.println("MakeIndexFixtures OK " + args[0]);
    }
}
