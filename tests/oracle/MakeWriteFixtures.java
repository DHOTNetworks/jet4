// Deterministic write/transaction fixture (Phase 6).
//
// Jackcess-authored tables exercising LONG autonumber allocation, column
// Required/AllowZeroLength properties, and update grow/shrink rows.
//
// Usage: MakeWriteFixtures <output.mdb>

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

public final class MakeWriteFixtures {

    private static String repeat(char c, int n) {
        StringBuilder sb = new StringBuilder(n);
        for (int i = 0; i < n; i++) sb.append(c);
        return sb.toString();
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 1) {
            System.err.println("usage: MakeWriteFixtures <output.mdb>");
            System.exit(2);
        }
        Path path = Paths.get(args[0]);
        if (Files.exists(path)) Files.delete(path);
        Path tmp = Paths.get(path.toString() + ".tmp");
        if (Files.exists(tmp)) Files.delete(tmp);

        try (Database db = new DatabaseBuilder(path.toFile())
                .setFileFormat(Database.FileFormat.V2000)
                .create()) {

            Table auto = new TableBuilder("T_auto")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG).setAutoNumber(true))
                    .addColumn(new ColumnBuilder("Label", DataType.TEXT).setLength(20))
                    .addIndex(new IndexBuilder("UQ_Label").addColumns("Label").setUnique())
                    .setPrimaryKey("Id")
                    .toTable(db);
            auto.addRow(null, "a");
            auto.addRow(null, "b");
            auto.addRow(null, "c");

            Table cons = new TableBuilder("T_cons")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Req", DataType.TEXT).setLength(20)
                                       .putProperty("Required", DataType.BOOLEAN, Boolean.TRUE)
                                       .putProperty("AllowZeroLength", DataType.BOOLEAN, Boolean.FALSE))
                    .addColumn(new ColumnBuilder("Opt", DataType.TEXT).setLength(20))
                    .addColumn(new ColumnBuilder("Memo", DataType.MEMO)
                                       .putProperty("AllowZeroLength", DataType.BOOLEAN, Boolean.FALSE))
                    .addIndex(new IndexBuilder("IX_Id").addColumns("Id").setUnique())
                    .toTable(db);
            cons.addRow(1L, "one", "", "memo");
            cons.addRow(2L, "two", null, null);

            Table upd = new TableBuilder("T_upd")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Name", DataType.TEXT).setLength(510))
                    .addColumn(new ColumnBuilder("Val", DataType.LONG))
                    .addColumn(new ColumnBuilder("Memo", DataType.MEMO))
                    .addIndex(new IndexBuilder("IX_Id").addColumns("Id").setUnique())
                    .addIndex(new IndexBuilder("IX_Name").addColumns("Name"))
                    .toTable(db);
            upd.addRow(1L, repeat('a', 200), 10L, repeat('m', 100));
            upd.addRow(2L, "short", 20L, null);
            upd.addRow(3L, repeat('c', 50), 30L, repeat('n', 3000));
            upd.addRow(4L, "eqsize12ch", 40L, "x");
        }
        System.out.println("MakeWriteFixtures OK " + args[0]);
    }
}
