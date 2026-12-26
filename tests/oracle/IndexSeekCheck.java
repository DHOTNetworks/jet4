// Jackcess seek oracle for Phase 4 (index parity).
//
// Emits canonical WALK/WALKREV/FIND/RANGE lines for a fixed probe suite over
// the MakeIndexFixtures database.  The engine probe test emits the same
// lines from its own IndexCursor; run_index.sh diffs them.  Row ids are the
// physical (page,row) of the fixture both sides read.
//
// Usage: IndexSeekCheck <file.mdb>

import com.healthmarketscience.jackcess.CursorBuilder;
import com.healthmarketscience.jackcess.Database;
import com.healthmarketscience.jackcess.DatabaseBuilder;
import com.healthmarketscience.jackcess.Index;
import com.healthmarketscience.jackcess.IndexCursor;
import com.healthmarketscience.jackcess.Row;
import com.healthmarketscience.jackcess.Table;
import com.healthmarketscience.jackcess.impl.RowIdImpl;

import java.io.File;

public final class IndexSeekCheck {

    private static String rid(Row r) {
        if (r == null) return "NONE";
        RowIdImpl id = (RowIdImpl) r.getId();
        return id.getPageNumber() + "/" + id.getRowNumber();
    }

    private static Index getIndex(Table t, String name) {
        for (Index ix : t.getIndexes()) {
            if (ix.getName().equals(name)) return ix;
        }
        throw new IllegalStateException("no index " + name + " on " + t.getName());
    }

    private static void walk(Table t, String ixName) throws Exception {
        IndexCursor ic = CursorBuilder.createCursor(getIndex(t, ixName));
        long count = 0;
        String first = "NONE", last = "NONE";
        ic.beforeFirst();
        while (ic.moveToNextRow()) {
            Row r = ic.getCurrentRow();
            if (count == 0) first = rid(r);
            last = rid(r);
            count++;
        }
        System.out.println("WALK " + t.getName() + " " + ixName + " " + count + " " + first + " " + last);
        ic.afterLast();
        StringBuilder rev = new StringBuilder();
        for (int k = 0; k < 3; k++) {
            if (ic.moveToPreviousRow()) {
                if (rev.length() > 0) rev.append(",");
                rev.append(rid(ic.getCurrentRow()));
            }
        }
        System.out.println("WALKREV " + t.getName() + " " + ixName + " "
                           + (rev.length() == 0 ? "NONE" : rev.toString()));
    }

    private static void find(Table t, String ixName, String label, Object... vals) throws Exception {
        IndexCursor ic = CursorBuilder.createCursor(getIndex(t, ixName));
        Row r = ic.findRowByEntry(vals);
        System.out.println("FIND " + t.getName() + " " + ixName + " " + label + " " + rid(r));
    }

    private static void range(Table t, String ixName, String label,
                              Object[] start, boolean startIncl,
                              Object[] end, boolean endIncl) throws Exception {
        CursorBuilder cb = t.newCursor().setIndex(getIndex(t, ixName));
        if (start != null) cb.setStartEntry(start);
        cb.setStartRowInclusive(startIncl);
        if (end != null) cb.setEndEntry(end);
        cb.setEndRowInclusive(endIncl);
        IndexCursor ic = cb.toIndexCursor();
        long count = 0;
        String first = "NONE", last = "NONE";
        ic.beforeFirst();
        while (ic.moveToNextRow()) {
            Row r = ic.getCurrentRow();
            if (count == 0) first = rid(r);
            last = rid(r);
            count++;
        }
        System.out.println("RANGE " + t.getName() + " " + ixName + " " + label + " " + count + " " + first + " " + last);
    }

    private static String repeat(char c, int n) {
        StringBuilder sb = new StringBuilder(n);
        for (int i = 0; i < n; i++) sb.append(c);
        return sb.toString();
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 1) {
            System.err.println("usage: IndexSeekCheck <file.mdb>");
            System.exit(2);
        }
        try (Database db = new DatabaseBuilder(new File(args[0])).setReadOnly(true).open()) {
            Table eq = db.getTable("T_eq");
            Table mix = db.getTable("T_mix");
            Table uniq = db.getTable("T_uniq");
            Table trail = db.getTable("T_trail");
            Table lng = db.getTable("T_long");
            Table bulk = db.getTable("T_bulk");

            walk(eq, "IX_Name");
            walk(eq, "IX_NameDesc");
            walk(eq, "UQ_Val");
            walk(mix, "IX_Mix");
            walk(uniq, "UQ_Code");
            walk(trail, "IX_Txt");
            walk(lng, "IX_AB");
            walk(bulk, "IX_Id");

            find(eq, "IX_Name", "eq_name_same", "same");
            find(eq, "IX_Name", "eq_name_null", new Object[]{null});
            find(eq, "IX_Name", "eq_name_aaaa", "aaaa");
            find(eq, "IX_NameDesc", "eq_desc_same", "same");
            find(eq, "UQ_Val", "eq_val_7", 7L);
            find(eq, "UQ_Val", "eq_val_absent_hi", 999999L);
            find(eq, "UQ_Val", "eq_val_absent_lo", -1L);

            find(mix, "IX_Mix", "mix_prefix_a", "a");
            find(mix, "IX_Mix", "mix_prefix_b", "b");
            find(mix, "IX_Mix", "mix_prefix_null", new Object[]{null});
            find(mix, "IX_Mix", "mix_full_a5", "a", 5L);
            find(mix, "IX_Mix", "mix_full_a4", "a", 4L);

            find(uniq, "UQ_Code", "uniq_case", "ALPHA");
            find(uniq, "UQ_Code", "uniq_null", new Object[]{null});
            find(uniq, "UQ_Code", "uniq_absent", "gamma");

            find(trail, "IX_Txt", "trail_a", "a");
            find(trail, "IX_Txt", "trail_aspace", "a ");

            String a255 = repeat('a', 255);
            String b1 = "b" + repeat('a', 254);
            find(lng, "IX_AB", "long_b1", a255, b1);

            find(bulk, "IX_Id", "bulk_1234", 1234L);
            find(bulk, "IX_Id", "bulk_absent_hi", 3000L);
            find(bulk, "IX_Id", "bulk_absent_lo", -5L);

            range(mix, "IX_Mix", "mix_a", new Object[]{"a"}, true, new Object[]{"a"}, true);
            range(bulk, "IX_Id", "bulk_100_200", new Object[]{100L}, true, new Object[]{200L}, false);
            range(bulk, "IX_Id", "bulk_100x_200", new Object[]{100L}, false, new Object[]{200L}, true);
            range(eq, "IX_NameDesc", "eq_desc_same", new Object[]{"same"}, true, new Object[]{"same"}, true);
            range(uniq, "UQ_Code", "uniq_nulls", new Object[]{null}, true, new Object[]{null}, true);
        }
    }
}
