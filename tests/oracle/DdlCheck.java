// Jackcess read-back for Phase 3B DDL tests.
//
// Prints one canonical line per user table, column, index and relationship.
// The DDL test asserts on these lines, so this is an independent oracle
// (Jackcess, not the engine) for the resulting schema.

import com.healthmarketscience.jackcess.Column;
import com.healthmarketscience.jackcess.Database;
import com.healthmarketscience.jackcess.DatabaseBuilder;
import com.healthmarketscience.jackcess.Index;
import com.healthmarketscience.jackcess.Relationship;
import com.healthmarketscience.jackcess.Table;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

public final class DdlCheck {

    public static void main(String[] args) throws Exception {
        if (args.length != 1) {
            System.err.println("Usage: DdlCheck <file.mdb>");
            System.exit(2);
        }
        try (Database db = DatabaseBuilder.open(new java.io.File(args[0]))) {
            List<String> tables = new ArrayList<>(db.getTableNames());
            Collections.sort(tables);
            for (String name : tables) {
                if (name.startsWith("MSys")) continue;
                Table table = db.getTable(name);
                System.out.println("TABLE " + name + " rows=" + table.getRowCount());
                for (Column c : table.getColumns()) {
                    System.out.println("COL " + name + " " + c.getName() +
                            " type=" + c.getType().getValue() +
                            " size=" + c.getLength() +
                            " var=" + (c.isVariableLength() ? "1" : "0"));
                }
                List<String> idxLines = new ArrayList<>();
                for (Index idx : table.getIndexes()) {
                    StringBuilder line = new StringBuilder();
                    line.append("IDX ").append(name).append(' ').append(idx.getName())
                        .append(" unique=").append(idx.isUnique() ? "1" : "0")
                        .append(" primary=").append(idx.isPrimaryKey() ? "1" : "0")
                        .append(" cols=");
                    boolean first = true;
                    for (Index.Column ic : idx.getColumns()) {
                        if (!first) line.append(',');
                        first = false;
                        line.append(ic.getName()).append(':')
                            .append(ic.isAscending() ? "A" : "D");
                    }
                    idxLines.add(line.toString());
                }
                Collections.sort(idxLines);
                for (String line : idxLines) System.out.println(line);
            }

            List<String> rels = new ArrayList<>();
            for (Relationship r : db.getRelationships()) {
                StringBuilder line = new StringBuilder();
                line.append("REL ").append(r.getName()).append(' ')
                    .append(r.getFromTable().getName()).append("->")
                    .append(r.getToTable().getName())
                    .append(" ri=").append(r.hasReferentialIntegrity() ? "1" : "0")
                    .append(" cols=");
                for (int i = 0; i < r.getFromColumns().size(); i++) {
                    if (i > 0) line.append(',');
                    line.append(r.getToColumns().get(i).getName()).append("<-")
                        .append(r.getFromColumns().get(i).getName());
                }
                rels.add(line.toString());
            }
            Collections.sort(rels);
            for (String line : rels) System.out.println(line);
        }
    }
}
