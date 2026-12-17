// SPDX-License-Identifier: Apache-2.0
package xj380.service;

import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.net.URI;
import java.net.http.HttpClient;
import java.net.http.HttpRequest;
import java.net.http.HttpResponse;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.KeyStore;
import java.security.cert.CertificateFactory;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Hashtable;
import java.util.concurrent.TimeUnit;
import javax.naming.directory.InitialDirContext;
import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLHandshakeException;
import javax.net.ssl.TrustManagerFactory;

final class NetworkChecks {
    private final Path work, ca;
    private final String token, host;
    private final int httpPort, httpsPort, dnsPort, tcpPort;

    NetworkChecks(Path work, String token, String host, int http, int https, int dns, int tcp, Path ca) {
        this.work = work; this.token = token; this.host = host; this.ca = ca;
        httpPort = http; httpsPort = https; dnsPort = dns; tcpPort = tcp;
    }

    void dnsAndTcp() throws Exception {
        // JNDI's explicit DNS provider exercises actual UDP DNS without a
        // privileged host port or a static /etc/hosts answer.
        Hashtable<String, String> environment = new Hashtable<>();
        environment.put("java.naming.factory.initial", "com.sun.jndi.dns.DnsContextFactory");
        environment.put("java.naming.provider.url", "dns://" + host + ":" + dnsPort + "/");
        environment.put("com.sun.jndi.dns.timeout.initial", "3000");
        environment.put("com.sun.jndi.dns.timeout.retries", "1");
        InitialDirContext context = new InitialDirContext(environment);
        try {
            var attributes = context.getAttributes(token + ".java.test", new String[]{"A"});
            ProbeSupport.require(attributes.get("A") != null && attributes.get("A").get().equals("10.0.2.2"),
                    "controlled DNS A response");
            try {
                context.getAttributes("missing-" + token + ".java.test", new String[]{"A"});
                throw new AssertionError("DNS NXDOMAIN accepted");
            } catch (javax.naming.NameNotFoundException expected) { }
        } finally { context.close(); }
        InetAddress[] addresses = InetAddress.getAllByName("example.com");
        ProbeSupport.require(addresses.length > 0, "default system DNS returned no addresses");
        StringBuilder resolved = new StringBuilder();
        for (InetAddress address : addresses) resolved.append(address.getHostAddress()).append('\n');
        Files.writeString(work.resolve("dns.txt"), resolved);
        try (Socket socket = new Socket()) {
            socket.connect(new InetSocketAddress(host, tcpPort), 10000);
            socket.setSoTimeout(10000);
            byte[] bytes = ("tcp:" + token + ":中文\n").getBytes(StandardCharsets.UTF_8);
            socket.getOutputStream().write(bytes);
            socket.shutdownOutput();
            ProbeSupport.require(java.util.Arrays.equals(socket.getInputStream().readAllBytes(), bytes), "TCP EOF/echo");
        }
    }

    private HttpClient.Builder client() {
        return HttpClient.newBuilder().connectTimeout(Duration.ofSeconds(10))
                .version(HttpClient.Version.HTTP_1_1).followRedirects(HttpClient.Redirect.NORMAL);
    }

    private HttpRequest request(String scheme, String hostname, int port, String path) {
        return HttpRequest.newBuilder(URI.create(scheme + "://" + hostname + ":" + port + path))
                .timeout(Duration.ofSeconds(20)).header("X-Probe", token).build();
    }

    void httpClient() throws Exception {
        HttpClient client = client().build();
        String prefix = "http://" + host + ":" + httpPort;
        var response = client.send(request("http", host, httpPort, "/redirect"), HttpResponse.BodyHandlers.ofString());
        ProbeSupport.require(response.statusCode() == 200 && response.body().equals("http:" + token + "\n"),
                "HTTP redirect/body mismatch");
        byte[] body = new byte[131071];
        for (int index = 0; index < body.length; index++) body[index] = (byte)(index * 17 + 3);
        var post = HttpRequest.newBuilder(URI.create(prefix + "/echo")).timeout(Duration.ofSeconds(30))
                .header("X-Probe", token).POST(HttpRequest.BodyPublishers.ofByteArray(body)).build();
        ProbeSupport.require(java.util.Arrays.equals(client.send(post, HttpResponse.BodyHandlers.ofByteArray()).body(), body),
                "large HTTP POST/response bytes");
        var requests = new ArrayList<java.util.concurrent.CompletableFuture<HttpResponse<String>>>();
        for (int index = 0; index < 4; index++)
            requests.add(client.sendAsync(request("http", host, httpPort, "/async/" + index),
                    HttpResponse.BodyHandlers.ofString()));
        for (var pending : requests) {
            var result = pending.get(30, TimeUnit.SECONDS);
            ProbeSupport.require(result.statusCode() == 200 && result.body().equals("http:" + token + "\n"),
                    "async HTTP result");
        }
        try {
            var slow = HttpRequest.newBuilder(URI.create(prefix + "/slow")).timeout(Duration.ofMillis(300))
                    .header("X-Probe", token).build();
            client.send(slow, HttpResponse.BodyHandlers.ofString());
            throw new AssertionError("HTTP timeout did not fire");
        } catch (java.net.http.HttpTimeoutException expected) { }
        Files.writeString(work.resolve("http-client.txt"), "token=" + token + "\nbody-bytes=131071\nasync=4\n");
    }

    private SSLContext trustedContext() throws Exception {
        KeyStore store = KeyStore.getInstance(KeyStore.getDefaultType());
        store.load(null, null);
        try (var input = Files.newInputStream(ca)) {
            store.setCertificateEntry("java-probe-ca", CertificateFactory.getInstance("X.509").generateCertificate(input));
        }
        TrustManagerFactory managers = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
        managers.init(store);
        SSLContext context = SSLContext.getInstance("TLS");
        context.init(null, managers.getTrustManagers(), null);
        return context;
    }

    private void expectTlsFailure(HttpClient client, String hostname) throws Exception {
        try {
            client.send(request("https", hostname, httpsPort, "/tls"), HttpResponse.BodyHandlers.ofString());
            throw new AssertionError("invalid TLS connection was accepted: " + hostname);
        } catch (SSLHandshakeException expected) { }
    }

    void tlsValidation() throws Exception {
        ProbeSupport.require(!Boolean.getBoolean("jdk.internal.httpclient.disableHostnameVerification"),
                "hostname verification globally disabled");
        expectTlsFailure(client().build(), host);
        HttpClient trusted = client().sslContext(trustedContext()).build();
        var result = trusted.send(request("https", host, httpsPort, "/tls"), HttpResponse.BodyHandlers.ofString());
        ProbeSupport.require(result.statusCode() == 200 && result.body().equals("https:" + token + "\n"),
                "trusted TLS response");
        ProbeSupport.require(result.sslSession().isPresent()
                && result.sslSession().get().getPeerCertificates().length > 0, "TLS peer not authenticated");
        // The runner maps this hostname to the fixture, whose certificate has
        // only the positive IP SAN. Trust alone must not bypass hostname checks.
        expectTlsFailure(trusted, System.getProperty("java.probe.wrongHost", "wrong.java.test"));
        Files.writeString(work.resolve("tls.txt"), "token=" + token + "\nprotocol="
                + result.sslSession().get().getProtocol() + "\ntrusted=true\nuntrusted-rejected=true\nhostname-rejected=true\n");
    }
}
