// SPDX-License-Identifier: Apache-2.0
package xj380.ledger;

import com.google.gson.Gson;
import com.google.gson.JsonObject;
import com.google.gson.JsonParser;
import com.sun.net.httpserver.HttpExchange;
import com.sun.net.httpserver.HttpServer;
import java.io.IOException;
import java.lang.management.ManagementFactory;
import java.net.InetSocketAddress;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

public final class LedgerServer {
    private static final Gson JSON = new Gson();

    private static void reply(HttpExchange exchange, int status, Object result) throws IOException {
        byte[] bytes = JSON.toJson(result).getBytes(StandardCharsets.UTF_8);
        exchange.getResponseHeaders().set("Content-Type", "application/json; charset=utf-8");
        exchange.sendResponseHeaders(status, bytes.length);
        try (var output = exchange.getResponseBody()) { output.write(bytes); }
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 3) throw new IllegalArgumentException("PORT DATA_DIRECTORY TOKEN");
        Path directory = Path.of(args[1]);
        String token = args[2];
        Ledger ledger = new Ledger(directory);
        String vm = System.getProperty("java.vm.info");
        if (!vm.contains("mixed") || ManagementFactory.getRuntimeMXBean().getInputArguments().contains("-Xint"))
            throw new AssertionError("service requires enabled JIT");
        HttpServer server = HttpServer.create(new InetSocketAddress("0.0.0.0", Integer.parseInt(args[0])), 32);
        var workers = Executors.newFixedThreadPool(4);
        server.setExecutor(workers);
        CountDownLatch shutdown = new CountDownLatch(1);
        AtomicInteger requests = new AtomicInteger();
        server.createContext("/", exchange -> {
            try {
                if (!token.equals(exchange.getRequestHeaders().getFirst("X-Probe"))) {
                    reply(exchange, 403, Map.of("error", "token required"));
                    return;
                }
                requests.incrementAndGet();
                String path = exchange.getRequestURI().getPath();
                String method = exchange.getRequestMethod();
                if (path.equals("/health") && method.equals("GET")) {
                    reply(exchange, 200, Map.of("token", token, "vm", vm,
                            "version", System.getProperty("java.version"), "gson", Gson.class.getName()));
                } else if (path.equals("/entries") && method.equals("GET")) {
                    reply(exchange, 200, Map.of("token", token, "entries", ledger.entries(), "total", ledger.total()));
                } else if (path.equals("/entries") && method.equals("POST")) {
                    JsonObject input = JsonParser.parseString(new String(exchange.getRequestBody().readAllBytes(),
                            StandardCharsets.UTF_8)).getAsJsonObject();
                    reply(exchange, 201, ledger.add(input.get("name").getAsString(), input.get("amount").getAsLong()));
                } else if (path.equals("/shutdown") && method.equals("POST")) {
                    reply(exchange, 200, Map.of("token", token, "stopped", true));
                    shutdown.countDown();
                } else reply(exchange, 404, Map.of("error", "not found"));
            } catch (IllegalArgumentException | ArithmeticException invalid) {
                reply(exchange, 400, Map.of("error", invalid.getMessage()));
            } catch (Exception failure) {
                failure.printStackTrace();
                reply(exchange, 500, Map.of("error", failure.toString()));
            } finally { exchange.close(); }
        });
        server.start();
        System.out.println("MAVEN_SERVICE_READY " + token);
        System.out.flush();
        shutdown.await();
        server.stop(1);
        workers.shutdown();
        if (!workers.awaitTermination(30, TimeUnit.SECONDS)) throw new AssertionError("HTTP workers not stopped");
        Files.writeString(directory.resolve("server-result.json"), JSON.toJson(Map.of(
                "token", token, "requests", requests.get(), "entries", ledger.entries().size(), "total", ledger.total())));
        System.out.println("MAVEN_SERVICE_PASS " + token);
    }
}
