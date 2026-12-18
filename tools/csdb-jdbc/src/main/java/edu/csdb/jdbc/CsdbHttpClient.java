package edu.csdb.jdbc;

import java.io.IOException;
import java.net.URI;
import java.net.http.HttpClient;
import java.net.http.HttpRequest;
import java.net.http.HttpResponse;
import java.nio.charset.StandardCharsets;
import java.time.Duration;

/** 通过 HTTP POST /sql 执行 SQL；不使用数据库私有线协议。 */
final class CsdbHttpClient {

    private final String baseUrl;
    private final HttpClient http;

    CsdbHttpClient(String baseUrl) {
        this.baseUrl = baseUrl.endsWith("/") ? baseUrl.substring(0, baseUrl.length() - 1) : baseUrl;
        this.http = HttpClient.newBuilder()
                .connectTimeout(Duration.ofSeconds(5))
                .build();
    }

    SqlResponse postSql(String sql, String sessionId) throws IOException, InterruptedException {
        StringBuilder body = new StringBuilder("{\"sql\":")
                .append(JsonCodec.quoteJsonString(sql));
        if (sessionId != null && !sessionId.isEmpty()) {
            body.append(",\"session\":").append(JsonCodec.quoteJsonString(sessionId));
        }
        body.append("}");
        HttpRequest request = HttpRequest.newBuilder(URI.create(baseUrl + "/sql"))
                .timeout(Duration.ofSeconds(30))
                .header("Content-Type", "application/json; charset=utf-8")
                .POST(HttpRequest.BodyPublishers.ofString(body.toString(), StandardCharsets.UTF_8))
                .build();

        HttpResponse<String> response = http.send(request,
                HttpResponse.BodyHandlers.ofString(StandardCharsets.UTF_8));
        if (response.statusCode() != 200) {
            return SqlResponse.error("HTTP " + response.statusCode() + ": " + response.body());
        }
        try {
            return SqlResponse.fromJson(response.body());
        } catch (RuntimeException ex) {
            return SqlResponse.error("无法解析服务端响应：" + ex.getMessage()
                    + "；原始内容：" + response.body());
        }
    }
}
