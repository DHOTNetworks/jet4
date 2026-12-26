// Canonical Jet4 schema dump (Phase 3 oracle).
//
// Emits tab-separated, order-independent records describing everything the
// engine's schema API exposes:
//
//   TABLE    <name>  rows=<n>  cols=<n>  indexes=<n>
//   COLUMN   <table> <name> type=<TYPE> size=<n> fixed=<0|1>
//            auto=<0|1> autoguid=<0|1> hidden=<0|1> security=<0|1>
//            hyperlink=<0|1> compressed=<0|1> calculated=<0|1>
//            complex=<0|1> complexfk=<0|1> precision=<n> scale=<n>
//            sort=<value>:<version>
//   INDEX    <table> <name> primary=<0|1> unique=<0|1> ignoreNulls=<0|1>
//            cols=<col:A|col:D,...>
//   RELATION <name> oneToOne=<0|1> refIntegrity=<0|1> cascadeUpdates=<0|1>
//            cascadeDeletes=<0|1> cascadeNull=<0|1> leftOuter=<0|1>
//            rightOuter=<0|1> from=<table> to=<table>
//            cols=<from>.<col>-><to>.<col>,...
//   PROPERTY <object> <map> <name> type=<TYPE> ddl=<0|1> skip=<0|1> value=<v>
//
// Values use the same canonical renderings as CanonicalDump.  Run with
// TZ=UTC so any date property is reproducible.

import com.healthmarketscience.jackcess.Column;
import com.healthmarketscience.jackcess.DataType;
import com.healthmarketscience.jackcess.Database;
import com.healthmarketscience.jackcess.DatabaseBuilder;
import com.healthmarketscience.jackcess.Index;
import com.healthmarketscience.jackcess.PropertyMap;
import com.healthmarketscience.jackcess.Relationship;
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
import java.util.Date;
import java.util.List;
import java.util.TreeMap;
import java.util.TreeSet;

public final class SchemaDump {

    private static final DateTimeFormatter DATE_FORMAT =
            DateTimeFormatter.ofPattern("yyyy-MM-dd'T'HH:mm:ss.SSS");

    private static String escape(String s) {
        if (s == null) return "";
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

    private static String formatValue(Object v, DataType type) {
        if (v == null) return "\\N";
        if (v instanceof LocalDateTime) return DATE_FORMAT.format((LocalDateTime) v);
        if (v instanceof Date) {
            return DATE_FORMAT.format(LocalDateTime.ofInstant(
                    ((Date) v).toInstant(), ZoneId.systemDefault()));
        }
        switch (type) {
            case BOOLEAN:
                return ((Boolean) v) ? "1" : "0";
            case BYTE:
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
            case BINARY:
            case BIG_BINARY:
            case OLE:
                return hex((byte[]) v);
            case TEXT:
            case MEMO:
                return escape((String) v);
            case GUID:
                return v.toString().toLowerCase(java.util.Locale.ROOT);
            default:
                return escape(String.valueOf(v));
        }
    }

    private static String bool(boolean b) {
        return b ? "1" : "0";
    }

    /** Read an implementation-only predicate without tying the dump to an
     *  internal type name.  Falls back when the method is absent. */
    private static boolean reflectBool(Object target, String method, boolean fallback) {
        try {
            java.lang.reflect.Method m = target.getClass().getMethod(method);
            Object v = m.invoke(target);
            return (v instanceof Boolean) ? (Boolean) v : fallback;
        } catch (Exception ignored) {
            return fallback;
        }
    }

    private static void propertyLines(Writer w, String object, String map,
                                      PropertyMap props) throws Exception {
        if (props == null) return;
        for (PropertyMap.Property p : props) {
            w.write("PROPERTY\t");
            w.write(escape(object));
            w.write('\t');
            w.write(escape(map));
            w.write('\t');
            w.write(escape(p.getName()));
            w.write("\ttype=");
            w.write(p.getType().name());
            w.write("\tddl=");
            w.write(bool(p.isDdl()));
            w.write("\tskip=");
            w.write(bool(p.isSkipHandler()));
            w.write("\tvalue=");
            w.write(formatValue(p.getValue(), p.getType()));
            w.write('\n');
        }
    }

    private static void tableSchema(Writer w, Table table) throws Exception {
        String name = table.getName();
        List<? extends Column> columns = new ArrayList<>(table.getColumns());
        List<? extends Index> indexes = new ArrayList<>(table.getIndexes());

        w.write("TABLE\t");
        w.write(escape(name));
        w.write("\trows=");
        w.write(Long.toString(table.getRowCount()));
        w.write("\tcols=");
        w.write(Integer.toString(columns.size()));
        w.write("\tindexes=");
        w.write(Integer.toString(indexes.size()));
        w.write('\n');

        for (Column col : columns) {
            w.write("COLUMN\t");
            w.write(escape(name));
            w.write('\t');
            w.write(escape(col.getName()));
            w.write("\ttype=");
            w.write(col.getType().name());
            w.write("\tsize=");
            w.write(Integer.toString(col.getLength()));
            w.write("\tfixed=");
            w.write(bool(!col.isVariableLength()));
            w.write("\tauto=");
            w.write(bool(col.isAutoNumber()));
            w.write("\tautoguid=");
            w.write(bool(col.isAutoNumber() && col.getType() == DataType.GUID));
            w.write("\thidden=");
            w.write(bool(col.isHidden()));
            w.write("\tsecurity=");
            w.write(bool(col.isSecurityIdentifier()));
            w.write("\thyperlink=");
            w.write(bool(col.isHyperlink()));
            w.write("\tcompressed=");
            w.write(bool(col.isCompressedUnicode()));
            w.write("\tcalculated=");
            w.write(bool(col.isCalculated()));
            w.write("\tcomplex=");
            w.write(bool(col.getType() == DataType.COMPLEX_TYPE));
            w.write("\tcomplexfk=");
            w.write(bool(reflectBool(col, "isComplexValueForeignKey", false)));
            int precision = 0;
            int scale = 0;
            int sortValue = 0;
            int sortVersion = 0;
            if (col.getType() == DataType.NUMERIC ||
                col.getType() == DataType.MONEY ||
                col.getType() == DataType.FLOAT ||
                col.getType() == DataType.DOUBLE) {
                precision = col.getPrecision();
                scale = col.getScale();
            }
            if (col.getType() == DataType.TEXT || col.getType() == DataType.MEMO) {
                // SortOrder is exposed on the implementation; fall back to the
                // default (General Legacy) when absent.
                try {
                    java.lang.reflect.Method m =
                            col.getClass().getMethod("getTextSortOrder");
                    Object so = m.invoke(col);
                    if (so != null) {
                        java.lang.reflect.Method gv = so.getClass().getMethod("getValue");
                        java.lang.reflect.Method gver = so.getClass().getMethod("getVersion");
                        sortValue = ((Number) gv.invoke(so)).intValue();
                        sortVersion = ((Number) gver.invoke(so)).intValue();
                    }
                } catch (Exception ignored) {
                    sortValue = 1033;
                    sortVersion = 0;
                }
            }
            w.write("\tprecision=");
            w.write(Integer.toString(precision));
            w.write("\tscale=");
            w.write(Integer.toString(scale));
            w.write("\tsort=");
            w.write(Integer.toString(sortValue));
            w.write(':');
            w.write(Integer.toString(sortVersion));
            w.write('\n');
        }

        TreeMap<String, Index> byName = new TreeMap<>();
        for (Index idx : indexes) byName.put(idx.getName(), idx);
        for (Index idx : byName.values()) {
            w.write("INDEX\t");
            w.write(escape(name));
            w.write('\t');
            w.write(escape(idx.getName()));
            w.write("\tprimary=");
            w.write(bool(idx.isPrimaryKey()));
            w.write("\tunique=");
            w.write(bool(idx.isUnique()));
            w.write("\tignoreNulls=");
            w.write(bool(idx.shouldIgnoreNulls()));
            w.write("\tcols=");
            boolean first = true;
            for (Index.Column ic : idx.getColumns()) {
                if (!first) w.write(',');
                first = false;
                w.write(escape(ic.getName()));
                w.write(ic.isAscending() ? ":A" : ":D");
            }
            w.write('\n');
        }

        propertyLines(w, name, "default", table.getProperties());
        List<? extends Column> colSort = new ArrayList<>(columns);
        colSort.sort((a, b) -> a.getName().compareToIgnoreCase(b.getName()));
        for (Column col : colSort) {
            propertyLines(w, name, "column:" + col.getName(), col.getProperties());
        }
        TreeMap<String, Index> idxSort = new TreeMap<>();
        for (Index idx : indexes) idxSort.put(idx.getName(), idx);
        for (Index idx : idxSort.values()) {
            propertyLines(w, name, "index:" + idx.getName(), idx.getProperties());
        }
    }

    public static void main(String[] args) throws Exception {
        if (args.length < 1 || args.length > 2) {
            System.err.println("usage: SchemaDump <file.mdb> [out.tsv|-]");
            System.exit(2);
        }
        File file = new File(args[0]);
        String outPath = args.length > 1 ? args[1] : "-";

        Writer writer = outPath.equals("-")
                ? new BufferedWriter(new OutputStreamWriter(System.out, StandardCharsets.UTF_8))
                : new BufferedWriter(new OutputStreamWriter(
                        new FileOutputStream(outPath), StandardCharsets.UTF_8));

        try (Database db = new DatabaseBuilder(file).setReadOnly(true).open()) {
            List<String> names = new ArrayList<>(new TreeSet<>(db.getTableNames()));
            for (String name : names) {
                tableSchema(writer, db.getTable(name));
            }

            TreeMap<String, Relationship> rels = new TreeMap<>();
            for (Relationship rel : db.getRelationships()) {
                rels.put(rel.getName(), rel);
            }
            for (Relationship rel : rels.values()) {
                writer.write("RELATION\t");
                writer.write(escape(rel.getName()));
                writer.write("\toneToOne=");
                writer.write(bool(rel.isOneToOne()));
                writer.write("\trefIntegrity=");
                writer.write(bool(rel.hasReferentialIntegrity()));
                writer.write("\tcascadeUpdates=");
                writer.write(bool(rel.cascadeUpdates()));
                writer.write("\tcascadeDeletes=");
                writer.write(bool(rel.cascadeDeletes()));
                writer.write("\tcascadeNull=");
                writer.write(bool(rel.cascadeNullOnDelete()));
                writer.write("\tleftOuter=");
                writer.write(bool(rel.isLeftOuterJoin()));
                writer.write("\trightOuter=");
                writer.write(bool(rel.isRightOuterJoin()));
                writer.write("\tfrom=");
                writer.write(escape(rel.getFromTable().getName()));
                writer.write("\tto=");
                writer.write(escape(rel.getToTable().getName()));
                writer.write("\tcols=");
                boolean first = true;
                for (int i = 0; i < rel.getFromColumns().size(); i++) {
                    if (!first) writer.write(',');
                    first = false;
                    writer.write(escape(rel.getFromColumns().get(i).getName()));
                    writer.write("->");
                    writer.write(escape(rel.getToColumns().get(i).getName()));
                }
                writer.write('\n');
            }

            propertyLines(writer, "DB", "default", db.getDatabaseProperties());
            propertyLines(writer, "SummaryInfo", "default", db.getSummaryProperties());
            propertyLines(writer, "UserDefined", "default", db.getUserDefinedProperties());
        } finally {
            writer.flush();
            if (!outPath.equals("-")) writer.close();
        }
    }
}
