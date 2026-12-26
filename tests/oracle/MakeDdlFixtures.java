// Deterministic Jackcess-authored Jet4 fixture for Phase 3B DDL tests.
//
// Usage: MakeDdlFixtures <output-dir>

import com.healthmarketscience.jackcess.ColumnBuilder;
import com.healthmarketscience.jackcess.DataType;
import com.healthmarketscience.jackcess.Database;
import com.healthmarketscience.jackcess.DatabaseBuilder;
import com.healthmarketscience.jackcess.IndexBuilder;
import com.healthmarketscience.jackcess.RelationshipBuilder;
import com.healthmarketscience.jackcess.Table;
import com.healthmarketscience.jackcess.TableBuilder;

import java.io.File;
import java.math.BigDecimal;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.LinkedHashMap;
import java.util.Map;

public final class MakeDdlFixtures {

    private static Map<String, Object> row(Object... kv) {
        Map<String, Object> m = new LinkedHashMap<>();
        for (int i = 0; i < kv.length; i += 2) m.put((String) kv[i], kv[i + 1]);
        return m;
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 1) {
            System.err.println("Usage: MakeDdlFixtures <output-dir>");
            System.exit(2);
        }
        Path out = Paths.get(args[0]);
        Files.createDirectories(out);
        Path path = out.resolve("ddl-source.mdb");
        Files.deleteIfExists(path);
        Files.deleteIfExists(Paths.get(path.toString() + ".tmp"));

        try (Database db = new DatabaseBuilder(path.toFile())
                .setFileFormat(Database.FileFormat.V2000)
                .create()) {

            TableBuilder people = new TableBuilder("People")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("Name", DataType.TEXT)
                            .setLength(50)
                            .putProperty("Description", "full name")
                            .putProperty("Caption", "Name"))
                    .addColumn(new ColumnBuilder("Age", DataType.LONG))
                    .addColumn(new ColumnBuilder("Notes", DataType.MEMO))
                    .addColumn(new ColumnBuilder("Salary", DataType.MONEY))
                    .addColumn(new ColumnBuilder("Active", DataType.BOOLEAN))
                    .addIndex(new IndexBuilder("IX_Name").addColumns("Name"))
                    .setPrimaryKey("Id");
            Table p = people.toTable(db);
            p.addRowFromMap(row("Id", 1L, "Name", "Alice", "Age", 30L,
                    "Notes", "first person", "Salary", new BigDecimal("100.2500"),
                    "Active", true));
            p.addRowFromMap(row("Id", 2L, "Name", "Bob", "Age", 41L,
                    "Notes", "second person", "Salary", new BigDecimal("200.5000"),
                    "Active", false));
            p.addRowFromMap(row("Id", 3L, "Name", "Cara", "Age", 25L));

            TableBuilder orders = new TableBuilder("Orders")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG))
                    .addColumn(new ColumnBuilder("PersonId", DataType.LONG))
                    .addColumn(new ColumnBuilder("Total", DataType.MONEY))
                    .setPrimaryKey("Id");
            Table o = orders.toTable(db);
            o.addRowFromMap(row("Id", 10L, "PersonId", 1L, "Total", new BigDecimal("10.0000")));
            o.addRowFromMap(row("Id", 11L, "PersonId", 1L, "Total", new BigDecimal("11.5000")));
            o.addRowFromMap(row("Id", 12L, "PersonId", 2L, "Total", new BigDecimal("12.7500")));

            // Auto-number table: Phase 3B carries last_autonumber through
            // compact/repair instead of resetting it.
            TableBuilder auto = new TableBuilder("Auto")
                    .addColumn(new ColumnBuilder("Id", DataType.LONG).setAutoNumber(true))
                    .addColumn(new ColumnBuilder("Label", DataType.TEXT).setLength(40))
                    .setPrimaryKey("Id");
            Table a = auto.toTable(db);
            a.addRowFromMap(row("Label", "one"));
            a.addRowFromMap(row("Label", "two"));
            a.addRowFromMap(row("Label", "three"));

            // Non-enforced relationship (the Data.002 style: flags 0x2).
            new RelationshipBuilder("Orders", "People")
                    .addColumns("PersonId", "Id")
                    .setName("OrdersPeople")
                    .toRelationship(db);
        }

        System.out.println("MakeDdlFixtures: wrote " + path);
    }
}
