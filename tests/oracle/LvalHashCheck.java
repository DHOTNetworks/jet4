// Jackcess long-value oracle for Phase 5.
//
// Prints COUNT and per-row LVAL hash lines (SHA-256 of the MEMO's UTF-8
// bytes / the OLE's raw bytes; `null` vs `len:hash` distinguishes NULL from
// present-but-empty).  The engine probe test prints identical lines from
// its own decode; run_lval.sh diffs them.
//
// Usage: LvalHashCheck <file.mdb>

import com.healthmarketscience.jackcess.Database;
import com.healthmarketscience.jackcess.DatabaseBuilder;
import com.healthmarketscience.jackcess.Row;
import com.healthmarketscience.jackcess.Table;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;

public final class LvalHashCheck {

    private static String sha256(byte[] data) throws Exception {
        byte[] digest = MessageDigest.getInstance("SHA-256").digest(data);
        StringBuilder sb = new StringBuilder(digest.length * 2);
        for (byte b : digest) {
            sb.append(Character.forDigit((b >> 4) & 0xF, 16));
            sb.append(Character.forDigit(b & 0xF, 16));
        }
        return sb.toString();
    }

    private static String memoField(Object v) throws Exception {
        if (v == null) return "null";
        byte[] bytes = ((String) v).getBytes(StandardCharsets.UTF_8);
        return bytes.length + ":" + sha256(bytes);
    }

    private static String oleField(Object v) throws Exception {
        if (v == null) return "null";
        byte[] bytes = (byte[]) v;
        return bytes.length + ":" + sha256(bytes);
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 1) {
            System.err.println("usage: LvalHashCheck <file.mdb>");
            System.exit(2);
        }
        try (Database db = new DatabaseBuilder(new File(args[0])).setReadOnly(true).open()) {
            Table memo = db.getTable("T_memo");
            List<Row> rows = new ArrayList<>();
            for (Row r : memo) rows.add(r);
            rows.sort(Comparator.comparingLong(r -> ((Number) r.get("Id")).longValue()));
            System.out.println("COUNT T_memo " + rows.size());
            for (Row r : rows) {
                long id = ((Number) r.get("Id")).longValue();
                System.out.println("LVAL " + id + " memo=" + memoField(r.get("Memo"))
                                   + " ole=" + oleField(r.get("Ole")));
            }
            Table small = db.getTable("T_small");
            int n = 0;
            for (Row ignored : small) n++;
            System.out.println("COUNT T_small " + n);
        }
    }
}
