// Canonical Jet4 oracle dump (Phase 0).
//
// Emits exactly the same line format as `jet4_map dump`:
//
//   <table>\t<column>\t<TYPE>\t<value>
//   <table>\t__rows__\tCOUNT\t<n>
//
// Values are rendered deterministically (no locale, no timezone ambiguity):
//   null            -> \N
//   text/memo       -> escaped UTF-8 (\\ \t \n \r)
//   binary/ole      -> 0x<hex>
//   guid            -> {xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}
//   boolean         -> 1 / 0
//   money           -> fixed 4 decimal places
//   numeric         -> BigDecimal plain string
//   float/double    -> 0x<raw IEEE bits>
//   short date      -> yyyy-MM-ddTHH:mm:ss.SSS (civil, system zone)
//   ext date        -> yyyy-MM-ddTHH:mm:ss.SSS
//
// Compile with Jackcess 3.0.1 on the classpath.  The harness runs Java with
// TZ=UTC so the Date -> civil-time conversion is reproducible.

import com.healthmarketscience.jackcess.Column;
import com.healthmarketscience.jackcess.DataType;
import com.healthmarketscience.jackcess.Database;
import com.healthmarketscience.jackcess.DatabaseBuilder;
import com.healthmarketscience.jackcess.Row;
import com.healthmarketscience.jackcess.Table;

import java.io.BufferedWriter;
import java.io.File;
import java.io.FileOutputStream;
import java.io.OutputStreamWriter;
import java.io.Writer;
import java.math.BigDecimal;
import java.nio.charset.StandardCharsets;
import java.time.LocalDateTime;
import java.time.ZoneId;
import java.time.format.DateTimeFormatter;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Date;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.TreeSet;

public final class CanonicalDump {

    private static final DateTimeFormatter DATE_FORMAT =
            DateTimeFormatter.ofPattern("yyyy-MM-dd'T'HH:mm:ss.SSS");

    private static String escape(String s) {
        StringBuilder out = new StringBuilder(s.length() + 8);
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            switch (c) {
                case '\\': out.append("\\\\"); break;
                case '\t': out.append("\\t"); break;
                case '\n': out.append("\\n"); break;
                case '\r': out.append("\\r"); break;
                default: out.append(c); break;
            }
        }
        return out.toString();
    }

    private static String hex(byte[] bytes) {
        final char[] digits = "0123456789abcdef".toCharArray();
        StringBuilder out = new StringBuilder(2 + bytes.length * 2);
        out.append("0x");
        for (byte b : bytes) {
            out.append(digits[(b >> 4) & 0x0F]);
            out.append(digits[b & 0x0F]);
        }
        return out.toString();
    }

    private static String formatDate(Object value) {
        if (value instanceof LocalDateTime) {
            return DATE_FORMAT.format((LocalDateTime) value);
        }
        LocalDateTime ldt = LocalDateTime.ofInstant(
                ((Date) value).toInstant(), ZoneId.systemDefault());
        return DATE_FORMAT.format(ldt);
    }

    private static String formatLdt(Object value) {
        return DATE_FORMAT.format((LocalDateTime) value);
    }

    private static String value(Object v, Column col) {
        if (v == null) return "\\N";
        DataType type = col.getType();
        switch (type) {
            case BOOLEAN:
                return ((Boolean) v) ? "1" : "0";
            case BYTE:
                // Jet BYTE is unsigned 0..255; Java exposes it as signed byte.
                return Integer.toString(((Number) v).intValue() & 0xFF);
            case INT:
            case LONG:
            case BIG_INT:
                return v.toString();
            case MONEY:
                return ((BigDecimal) v).setScale(4).toPlainString();
            case NUMERIC:
                return ((BigDecimal) v).toPlainString();
            case FLOAT:
                return String.format("0x%08x",
                        Float.floatToRawIntBits(((Number) v).floatValue()));
            case DOUBLE:
                return String.format("0x%016x",
                        Double.doubleToRawLongBits(((Number) v).doubleValue()));
            case SHORT_DATE_TIME:
                return formatDate(v);
            case EXT_DATE_TIME:
                return formatLdt(v);
            case BINARY:
            case BIG_BINARY:
            case OLE:
                return hex((byte[]) v);
            case TEXT:
            case MEMO:
                return escape((String) v);
            case GUID:
                return v.toString().toLowerCase(java.util.Locale.ROOT);
            case COMPLEX_TYPE:
                return Integer.toString(((Number) v).intValue());
            default:
                return escape(String.valueOf(v));
        }
    }

    private static String typeLabel(Column col) {
        return col.getType().name();
    }

    public static void main(String[] args) throws Exception {
        if (args.length < 1 || args.length > 3) {
            System.err.println("usage: CanonicalDump <file.mdb> [out.tsv|-] [table1,table2]");
            System.exit(2);
        }
        File file = new File(args[0]);
        String outPath = args.length > 1 ? args[1] : "-";
        Set<String> only = null;
        if (args.length > 2 && !args[2].isEmpty()) {
            only = new HashSet<>(Arrays.asList(args[2].split(",")));
        }

        Writer writer = outPath.equals("-")
                ? new BufferedWriter(new OutputStreamWriter(System.out, StandardCharsets.UTF_8))
                : new BufferedWriter(new OutputStreamWriter(
                        new FileOutputStream(outPath), StandardCharsets.UTF_8));

        try (Database db = new DatabaseBuilder(file).setReadOnly(true).open()) {
            List<String> names = new ArrayList<>(new TreeSet<>(db.getTableNames()));
            for (String name : names) {
                if (only != null && !only.contains(name)) continue;
                Table table = db.getTable(name);
                List<Column> columns = new ArrayList<>(table.getColumns());
                long count = 0;
                for (Row row : table) {
                    count++;
                    for (Column col : columns) {
                        writer.write(escape(name));
                        writer.write('\t');
                        writer.write(escape(col.getName()));
                        writer.write('\t');
                        writer.write(typeLabel(col));
                        writer.write('\t');
                        writer.write(value(row.get(col.getName()), col));
                        writer.write('\n');
                    }
                }
                writer.write(escape(name));
                writer.write("\t__rows__\tCOUNT\t");
                writer.write(Long.toString(count));
                writer.write('\n');
            }
        } finally {
            writer.flush();
            if (!outPath.equals("-")) writer.close();
        }
    }
}
