package edu.csdb.jdbc;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * 最小递归下降 JSON 解析器。
 *
 * <p>csdbm 的 /sql 响应只包含 object/array/string/number/boolean/null，
 * JDBC 驱动不引入 Jackson 等第三方依赖。</p>
 */
final class JsonCodec {

    private final String s;
    private int pos;

    private JsonCodec(String s) {
        this.s = s;
    }

    static Object parse(String text) {
        if (text == null || text.isBlank()) {
            return null;
        }
        JsonCodec p = new JsonCodec(text);
        p.skipWhitespace();
        Object value = p.parseValue();
        p.skipWhitespace();
        if (p.pos != p.s.length()) {
            throw new IllegalArgumentException("JSON 尾部存在多余字符，位置 " + p.pos);
        }
        return value;
    }

    @SuppressWarnings("unchecked")
    static Map<String, Object> asObject(Object value) {
        if (value instanceof Map<?, ?> map) {
            return (Map<String, Object>) map;
        }
        throw new IllegalArgumentException("期望 JSON 对象");
    }

    @SuppressWarnings("unchecked")
    static List<Object> asArray(Object value) {
        if (value instanceof List<?> list) {
            return (List<Object>) list;
        }
        throw new IllegalArgumentException("期望 JSON 数组");
    }

    static String asString(Object value) {
        return value == null ? null : String.valueOf(value);
    }

    private Object parseValue() {
        skipWhitespace();
        if (pos >= s.length()) {
            throw new IllegalArgumentException("JSON 意外结束");
        }
        char c = s.charAt(pos);
        if (c == '{') {
            return parseObject();
        }
        if (c == '[') {
            return parseArray();
        }
        if (c == '"') {
            return parseString();
        }
        if (c == 't' || c == 'f') {
            return parseBoolean();
        }
        if (c == 'n') {
            return parseNull();
        }
        return parseNumber();
    }

    private Map<String, Object> parseObject() {
        Map<String, Object> obj = new LinkedHashMap<>();
        expect('{');
        skipWhitespace();
        if (peek() == '}') {
            pos++;
            return obj;
        }
        while (true) {
            skipWhitespace();
            String key = parseString();
            skipWhitespace();
            expect(':');
            Object value = parseValue();
            obj.put(key, value);
            skipWhitespace();
            char c = next();
            if (c == '}') {
                return obj;
            }
            if (c != ',') {
                throw new IllegalArgumentException("期望 , 或 }，位置 " + (pos - 1));
            }
        }
    }

    private List<Object> parseArray() {
        List<Object> arr = new ArrayList<>();
        expect('[');
        skipWhitespace();
        if (peek() == ']') {
            pos++;
            return arr;
        }
        while (true) {
            arr.add(parseValue());
            skipWhitespace();
            char c = next();
            if (c == ']') {
                return arr;
            }
            if (c != ',') {
                throw new IllegalArgumentException("期望 , 或 ]，位置 " + (pos - 1));
            }
        }
    }

    private String parseString() {
        expect('"');
        StringBuilder out = new StringBuilder();
        while (pos < s.length()) {
            char c = s.charAt(pos++);
            if (c == '"') {
                return out.toString();
            }
            if (c == '\\' && pos < s.length()) {
                char e = s.charAt(pos++);
                switch (e) {
                    case '"' -> out.append('"');
                    case '\\' -> out.append('\\');
                    case '/' -> out.append('/');
                    case 'b' -> out.append('\b');
                    case 'f' -> out.append('\f');
                    case 'n' -> out.append('\n');
                    case 'r' -> out.append('\r');
                    case 't' -> out.append('\t');
                    case 'u' -> {
                        if (pos + 4 > s.length()) {
                            throw new IllegalArgumentException("非法 \\u 转义");
                        }
                        String hex = s.substring(pos, pos + 4);
                        out.append((char) Integer.parseInt(hex, 16));
                        pos += 4;
                    }
                    default -> out.append(e);
                }
            } else {
                out.append(c);
            }
        }
        throw new IllegalArgumentException("JSON 字符串未闭合");
    }

    private Boolean parseBoolean() {
        if (s.startsWith("true", pos)) {
            pos += 4;
            return Boolean.TRUE;
        }
        if (s.startsWith("false", pos)) {
            pos += 5;
            return Boolean.FALSE;
        }
        throw new IllegalArgumentException("非法 JSON 字面量，位置 " + pos);
    }

    private Object parseNull() {
        if (s.startsWith("null", pos)) {
            pos += 4;
            return null;
        }
        throw new IllegalArgumentException("非法 JSON 字面量，位置 " + pos);
    }

    private Number parseNumber() {
        int start = pos;
        while (pos < s.length()) {
            char c = s.charAt(pos);
            if (Character.isDigit(c) || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E') {
                pos++;
            } else {
                break;
            }
        }
        String text = s.substring(start, pos);
        if (text.contains(".") || text.contains("e") || text.contains("E")) {
            return Double.parseDouble(text);
        }
        try {
            return Long.parseLong(text);
        } catch (NumberFormatException ex) {
            return Double.parseDouble(text);
        }
    }

    private void skipWhitespace() {
        while (pos < s.length() && Character.isWhitespace(s.charAt(pos))) {
            pos++;
        }
    }

    private char peek() {
        return pos < s.length() ? s.charAt(pos) : '\0';
    }

    private char next() {
        if (pos >= s.length()) {
            throw new IllegalArgumentException("JSON 意外结束");
        }
        return s.charAt(pos++);
    }

    private void expect(char expected) {
        char actual = next();
        if (actual != expected) {
            throw new IllegalArgumentException(
                    "期望 '" + expected + "'，实际 '" + actual + "'，位置 " + (pos - 1));
        }
    }

    static String quoteJsonString(String value) {
        if (value == null) {
            return "null";
        }
        StringBuilder out = new StringBuilder(value.length() + 8);
        out.append('"');
        for (int i = 0; i < value.length(); i++) {
            char c = value.charAt(i);
            switch (c) {
                case '"' -> out.append("\\\"");
                case '\\' -> out.append("\\\\");
                case '\n' -> out.append("\\n");
                case '\r' -> out.append("\\r");
                case '\t' -> out.append("\\t");
                case '\b' -> out.append("\\b");
                case '\f' -> out.append("\\f");
                default -> {
                    if (c < 0x20) {
                        out.append(String.format("\\u%04x", (int) c));
                    } else {
                        out.append(c);
                    }
                }
            }
        }
        out.append('"');
        return out.toString();
    }
}
