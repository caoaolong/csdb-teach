package edu.csdb.jdbc;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;

/** /sql 响应的驱动内部表示。 */
final class SqlResponse {

    final boolean ok;
    final String error;
    final String extra;
    final List<String> columns;
    final List<List<String>> rows;
    final int count;

    private SqlResponse(boolean ok, String error, String extra,
                        List<String> columns, List<List<String>> rows, int count) {
        this.ok = ok;
        this.error = error;
        this.extra = extra;
        this.columns = columns;
        this.rows = rows;
        this.count = count;
    }

    static SqlResponse error(String message) {
        return new SqlResponse(false, message, null, null, null, 0);
    }

    static SqlResponse fromJson(String text) {
        Object root = JsonCodec.parse(text);
        if (!(root instanceof Map)) {
            return error("服务端响应不是 JSON 对象：" + text);
        }
        Map<String, Object> m = JsonCodec.asObject(root);
        Object okValue = m.get("ok");
        boolean ok = Boolean.TRUE.equals(okValue)
                || (okValue instanceof Number n && n.intValue() != 0);
        String err = m.get("error") == null ? null : String.valueOf(m.get("error"));
        String extra = m.get("extra") == null ? null : String.valueOf(m.get("extra"));
        int count = 0;
        Object countValue = m.get("count");
        if (countValue instanceof Number n) {
            count = n.intValue();
        }

        List<String> columns = new ArrayList<>();
        boolean hasColumns = m.containsKey("columns") && m.get("columns") != null;
        if (hasColumns) {
            for (Object c : JsonCodec.asArray(m.get("columns"))) {
                columns.add(String.valueOf(c));
            }
        }

        List<List<String>> rows = new ArrayList<>();
        if (m.get("rows") != null) {
            for (Object row : JsonCodec.asArray(m.get("rows"))) {
                String csv = String.valueOf(row);
                rows.add(CsvCodec.parseLine(csv));
            }
        }

        return new SqlResponse(ok, err, extra,
                hasColumns ? columns : null,
                Collections.unmodifiableList(rows), count);
    }

    boolean hasResultSet() {
        return columns != null;
    }
}
