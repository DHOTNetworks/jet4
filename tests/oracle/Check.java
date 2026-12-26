// Jackcess read-back gate (roadmap Phase 3/5 "Check").
//
// Opens the database read-only, iterates every normal table through the
// table cursor and materialises every column value.  A table whose iterated
// row count differs from its TDEF row count is a failure.  This proves that
// an engine-written file is readable end-to-end by the reference
// implementation.
//
// Usage: Check <file.mdb>

import com.healthmarketscience.jackcess.Column;
import com.healthmarketscience.jackcess.Database;
import com.healthmarketscience.jackcess.DatabaseBuilder;
import com.healthmarketscience.jackcess.Row;
import com.healthmarketscience.jackcess.Table;

import java.io.File;
import java.util.ArrayList;
import java.util.List;
import java.util.TreeSet;

public final class Check {

    public static void main(String[] args) throws Exception {
        if (args.length != 1) {
            System.err.println("usage: Check <file.mdb>");
            System.exit(2);
        }
        File file = new File(args[0]);
        int tables = 0;
        long rows = 0;
        List<String> problems = new ArrayList<>();

        try (Database db = new DatabaseBuilder(file).setReadOnly(true).open()) {
            List<String> names = new ArrayList<>(new TreeSet<>(db.getTableNames()));
            for (String name : names) {
                Table table;
                try {
                    table = db.getTable(name);
                } catch (Exception e) {
                    problems.add(name + ": open failed: " + e);
                    continue;
                }
                int count = 0;
                try {
                    for (Row row : table.newCursor().toCursor()) {
                        ++count;
                        for (Column col : table.getColumns()) {
                            // Force every column through the codec; a lazy or
                            // corrupt value must fail here.
                            row.get(col.getName());
                        }
                    }
                } catch (Exception e) {
                    problems.add(name + ": row iteration failed after " + count + " rows: " + e);
                    continue;
                }
                ++tables;
                rows += count;
                if (count != table.getRowCount()) {
                    problems.add(name + ": iterated " + count + " rows, TDEF says "
                                 + table.getRowCount());
                }
            }
        }

        if (!problems.isEmpty()) {
            for (String p : problems) System.out.println("Check FAIL " + p);
            System.out.println("Check FAILED tables=" + tables + " rows=" + rows);
            System.exit(1);
        }
        System.out.println("Check OK tables=" + tables + " rows=" + rows);
    }
}
