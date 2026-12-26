// Jackcess read-back oracle for the Phase 6 write fixture (and for
// engine-written copies of it).  Prints AUTO/CONS/UPD hash lines sorted by
// Id; the engine probe test prints identical lines from its own reads.
//
// Usage: WriteCheck <file.mdb>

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

public final class WriteCheck {

    private static String sha256(byte[] data) throws Exception {
        byte[] digest = MessageDigest.getInstance("SHA-256").digest(data);
        StringBuilder sb = new StringBuilder(digest.length * 2);
        for (byte b : digest) {
            sb.append(Character.forDigit((b >> 4) & 0xF, 16));
            sb.append(Character.forDigit(b & 0xF, 16));
        }
        return sb.toString();
    }

    private static String textField(Object v) throws Exception {
        if (v == null) return "null";
        byte[] bytes = ((String) v).getBytes(StandardCharsets.UTF_8);
        return bytes.length + ":" + sha256(bytes);
    }

    private static List<Row> sorted(Table t) {
        List<Row> rows = new ArrayList<>();
        for (Row r : t) rows.add(r);
        rows.sort(Comparator.comparingLong(r -> ((Number) r.get("Id")).longValue()));
        return rows;
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 1) {
            System.err.println("usage: WriteCheck <file.mdb>");
            System.exit(2);
        }
        try (Database db = new DatabaseBuilder(new File(args[0])).setReadOnly(true).open()) {
            for (Row r : sorted(db.getTable("T_auto"))) {
                System.out.println("AUTO " + ((Number) r.get("Id")).longValue() + " " + r.get("Label"));
            }
            for (Row r : sorted(db.getTable("T_cons"))) {
                System.out.println("CONS " + ((Number) r.get("Id")).longValue()
                                   + " req=" + textField(r.get("Req"))
                                   + " opt=" + textField(r.get("Opt"))
                                   + " memo=" + textField(r.get("Memo")));
            }
            for (Row r : sorted(db.getTable("T_upd"))) {
                System.out.println("UPD " + ((Number) r.get("Id")).longValue()
                                   + " name=" + textField(r.get("Name"))
                                   + " val=" + ((Number) r.get("Val")).longValue()
                                   + " memo=" + textField(r.get("Memo")));
            }
        }
    }
}
