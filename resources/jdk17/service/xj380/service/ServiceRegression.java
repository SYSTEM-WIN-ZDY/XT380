// SPDX-License-Identifier: Apache-2.0
package xj380.service;

import java.nio.file.Files;
import java.nio.file.Path;

public final class ServiceRegression {
    public static void main(String[] args) throws Exception {
        if (args.length == 2 && args[0].equals("--jit-selftest")) {
            EchoServer.main(args);
            return;
        }
        if (args.length != 8) throw new IllegalArgumentException("work token host http https dns tcp ca required");
        Path work = Path.of(args[0]);
        Files.createDirectories(work);
        String token = args[1];
        ProbeSupport.require(System.getProperty("java.vm.info").contains("mixed"), "normal run not in mixed mode");
        ProcessChecks processes = new ProcessChecks(work, token);
        NetworkChecks network = new NetworkChecks(work, token, args[2],
                Integer.parseInt(args[3]), Integer.parseInt(args[4]), Integer.parseInt(args[5]),
                Integer.parseInt(args[6]), Path.of(args[7]));
        try {
            ProbeSupport.runCase(work, "process_environment", processes::environment);
            ProbeSupport.runCase(work, "process_pipes", processes::pipes);
            ProbeSupport.runCase(work, "process_redirect_pipeline", processes::redirectsAndPipeline);
            ProbeSupport.runCase(work, "process_timeout_reaping", processes::timeoutAndReaping);
            ProbeSupport.runCase(work, "dns_tcp", network::dnsAndTcp);
            ProbeSupport.runCase(work, "http_client", network::httpClient);
            ProbeSupport.runCase(work, "tls_validation", network::tlsValidation);
            String computed = ProbeSupport.exerciseJit();
            Files.writeString(work.resolve("jit-computation.txt"), computed + "\n");
            ProbeSupport.runCase(work, "http_server", () -> {
                String jar = System.getProperty("java.class.path");
                Process server = new ProcessBuilder(System.getProperty("java.probe.launcher", "/usr/bin/java17"),
                        "-jar", jar, "18080", work.toString(), token)
                        .redirectOutput(work.resolve("http-server.log").toFile())
                        .redirectError(work.resolve("http-server.stderr").toFile()).start();
                server.getOutputStream().close();
                try {
                    ProbeSupport.require(server.waitFor(180, java.util.concurrent.TimeUnit.SECONDS),
                            "server did not finish after host requests");
                    ProbeSupport.require(server.exitValue() == 0, "server JVM failed");
                    ProbeSupport.require(Files.readString(work.resolve("http-server.txt"))
                            .equals("token=" + token + "\nrequests=10\n"), "HTTP server final count");
                } finally {
                    if (server.isAlive()) server.destroyForcibly();
                    server.getInputStream().close();
                    server.getErrorStream().close();
                    server.getOutputStream().close();
                }
            });
            System.out.println("JAVA_SERVICE_PASS " + token + " cases=8");
        } finally { processes.cleanup(); }
    }
}
