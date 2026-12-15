package edu.csdb.jdbc;

import java.net.URI;

/**
 * JDBC URL 解析。
 *
 * <p>支持两种写法：</p>
 * <ul>
 *   <li>{@code jdbc:csdb://127.0.0.1:18080}</li>
 *   <li>{@code jdbc:csdb:http://127.0.0.1:18080}</li>
 * </ul>
 *
 * <p>当前 csdbm 启动时已经绑定一个数据库文件，因此 URL 中的路径只用于展示，
 * 不参与服务端选库。</p>
 */
final class CsdbUrl {

    static final String PREFIX = "jdbc:csdb:";

    private CsdbUrl() {
    }

    static boolean accepts(String url) {
        return url != null && url.startsWith(PREFIX);
    }

    /** 返回 csdbm HTTP 根地址，例如 {@code http://127.0.0.1:18080}。 */
    static String httpBase(String url) {
        if (!accepts(url)) {
            return null;
        }
        String rest = url.substring(PREFIX.length()).trim();
        if (rest.isEmpty()) {
            throw new IllegalArgumentException("缺少主机和端口，例如 jdbc:csdb://127.0.0.1:18080");
        }

        URI uri;
        if (rest.startsWith("http://") || rest.startsWith("https://")) {
            uri = URI.create(rest);
        } else if (rest.startsWith("//")) {
            uri = URI.create("http:" + rest);
        } else {
            throw new IllegalArgumentException(
                    "无法识别的 CSDB URL：" + url + "，应为 jdbc:csdb://host:port");
        }

        if (uri.getHost() == null || uri.getPort() < 0) {
            throw new IllegalArgumentException("CSDB URL 必须包含主机和端口：" + url);
        }
        String scheme = uri.getScheme();
        int port = uri.getPort();
        return scheme + "://" + uri.getHost() + ":" + port;
    }
}
