// SPDX-License-Identifier: Apache-2.0
package xj380.service;

import com.sun.net.httpserver.HttpServer;
import java.net.InetSocketAddress;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

public final class EchoServer {
    public static void main(String[] args) throws Exception {
        if (args.length == 2 && args[0].equals("--jit-selftest")) {
            System.out.println("JAVA_SERVICE_JIT_PASS " + args[1] + " " + ProbeSupport.exerciseJit());
            return;
        }
        int port = args.length > 0 ? Integer.parseInt(args[0]) : 8080;
        Path work = args.length > 1 ? Path.of(args[1]) : Path.of(".");
        String token = args.length > 2 ? args[2] : "manual";
        Files.createDirectories(work);
        HttpServer server = HttpServer.create(new InetSocketAddress("0.0.0.0", port), 16);
        var executor = Executors.newFixedThreadPool(4);
        CountDownLatch stopped = new CountDownLatch(1);
        AtomicInteger requests = new AtomicInteger();
        server.setExecutor(executor);
        server.createContext("/", exchange -> {
            String path = exchange.getRequestURI().toASCIIString();
            String incoming = new String(exchange.getRequestBody().readAllBytes(), StandardCharsets.UTF_8);
            int count = requests.incrementAndGet();
            String response = token + "\n" + exchange.getRequestMethod() + "\n" + path + "\n"
                    + count + "\n" + incoming;
            byte[] bytes = response.getBytes(StandardCharsets.UTF_8);
            boolean shutdown = path.equals("/shutdown") && token.equals(exchange.getRequestHeaders().getFirst("X-Probe"));
            exchange.getResponseHeaders().set("Content-Type", "text/plain; charset=utf-8");
            exchange.getResponseHeaders().set("X-Java-VM", System.getProperty("java.vm.info"));
            exchange.getResponseHeaders().set("X-Java-Version", System.getProperty("java.version"));
            exchange.sendResponseHeaders(200, bytes.length);
            try (var output = exchange.getResponseBody()) { output.write(bytes); }
            if (shutdown) stopped.countDown();
        });
        try {
            server.start();
            System.out.println("JAVA_SERVICE_READY " + token);
            stopped.await();
        } finally {
            server.stop(0);
            executor.shutdown();
            ProbeSupport.require(executor.awaitTermination(30, TimeUnit.SECONDS), "HTTP executor did not stop");
        }
        Files.writeString(work.resolve("http-server.txt"), "token=" + token + "\nrequests=" + requests.get() + "\n");
    }
}
