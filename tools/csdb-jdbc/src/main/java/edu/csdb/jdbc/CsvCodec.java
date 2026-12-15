package edu.csdb.jdbc;

import java.util.ArrayList;
import java.util.List;

/**
 * 解析服务端 rows 数组中的单行 CSV。
 *
 * <p>服务端先输出标准 CSV（含逗号/引号/换行的字段用双引号包裹，
 * 字段内引号双写），随后再把整行作为 JSON 字符串传输；JSON 解码后使用本类。</p>
 */
final class CsvCodec {

    private CsvCodec() {
    }

    static List<String> parseLine(String line) {
        List<String> fields = new ArrayList<>();
        StringBuilder field = new StringBuilder();
        boolean inQuotes = false;
        boolean fieldStarted = false;

        if (line == null) {
            return fields;
        }

        for (int i = 0; i < line.length(); i++) {
            char c = line.charAt(i);
            if (inQuotes) {
                if (c == '"') {
                    if (i + 1 < line.length() && line.charAt(i + 1) == '"') {
                        field.append('"');
                        i++;
                    } else {
                        inQuotes = false;
                    }
                } else {
                    field.append(c);
                }
                continue;
            }

            if (c == '"' && !fieldStarted) {
                inQuotes = true;
                fieldStarted = true;
            } else if (c == ',') {
                fields.add(field.toString());
                field.setLength(0);
                fieldStarted = false;
            } else {
                field.append(c);
                fieldStarted = true;
            }
        }

        fields.add(field.toString());
        return fields;
    }
}
