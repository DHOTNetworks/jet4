// Jackcess index read-back gate (roadmap Phase 4 "IndexCheck").
//
// For every table and every logical index, walks the index cursor and
// materialises each entry's row.  Unless the index ignores nulls, the walked
// entry count must equal the table's live row count.  A failure here means the
// engine wrote an index page, divider, or row-id reference that Jackcess
// cannot traverse.
//
// Usage: IndexCheck <file.mdb>

import com.healthmarketscience.jackcess.Database;
import com.healthmarketscience.jackcess.DatabaseBuilder;
import com.healthmarketscience.jackcess.Index;
import com.healthmarketscience.jackcess.Row;
import com.healthmarketscience.jackcess.Table;

import java.io.File;
import java.util.ArrayList;
import java.util.List;
import java.util.TreeSet;

public final class IndexCheck {

    public static void main(String[] args) throws Exception {
        if (args.length != 1) {
            System.err.println("usage: IndexCheck <file.mdb>");
            System.exit(2);
        }
        File file = new File(args[0]);
        int tables = 0;
        int indexes = 0;
        long entries = 0;
        int skipped = 0;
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
                ++tables;
                for (Index idx : table.getIndexes()) {
                    int count = 0;
                    try {
                        for (Row ignored : table.newCursor().setIndex(idx).toCursor()) {
                            ++count;
                        }
                    } catch (Exception e) {
                        problems.add(name + "." + idx.getName()
                                     + ": index walk failed after " + count + " entries: " + e);
                        continue;
                    }
                    ++indexes;
                    entries += count;
                    if (idx.shouldIgnoreNulls()) {
                        ++skipped;
                        continue;
                    }
                    if (count != table.getRowCount()) {
                        problems.add(name + "." + idx.getName() + ": walked " + count
                                     + " entries, table has " + table.getRowCount() + " rows");
                    }
                }
            }
        }

        if (!problems.isEmpty()) {
            for (String p : problems) System.out.println("IndexCheck FAIL " + p);
            System.out.println("IndexCheck FAILED tables=" + tables + " indexes=" + indexes
                               + " entries=" + entries);
            System.exit(1);
        }
        System.out.println("IndexCheck OK tables=" + tables + " indexes=" + indexes
                           + " entries=" + entries + " ignoreNullIndexes=" + skipped);
    }
}
