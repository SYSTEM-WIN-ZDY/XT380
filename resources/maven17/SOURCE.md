# Maven 3.10.1 distribution

This optional component runs as an independent Java application. Its files are
not linked into the XJ380 kernel, XAPI, or proprietary native applications.
The original binary archive is fixed by SHA-256 and the Apache-published
SHA-512 in `runtime.lock.json`. All archive files, including LICENSE, NOTICE,
every `lib/*.license`, and notices inside dependency JARs, are retained unchanged.

Upstream: https://maven.apache.org/

Distribution source archive:
https://archive.apache.org/dist/maven/maven-3/3.10.1/source/apache-maven-3.10.1-src.tar.gz

Review the distribution's complete LICENSE and NOTICE for component terms.
Maven's Apache-2.0 license does not replace dependency licenses. In particular,
the unchanged Jakarta annotations and Eclipse Sisu components include Eclipse
Public License terms and source-access requirements. Corresponding upstream
sources are publicly available at these exact versioned locations:

- https://repo.maven.apache.org/maven2/jakarta/annotation/jakarta.annotation-api/1.3.5/jakarta.annotation-api-1.3.5-sources.jar
- https://repo.maven.apache.org/maven2/org/eclipse/sisu/org.eclipse.sisu.inject/1.1.2/org.eclipse.sisu.inject-1.1.2-sources.jar
- https://repo.maven.apache.org/maven2/org/eclipse/sisu/org.eclipse.sisu.plexus/1.1.2/org.eclipse.sisu.plexus-1.1.2-sources.jar

Other bundled components carry Apache-2.0, BSD, MIT, or public-domain terms as
specified in their own notices. No third-party implementation is copied into
first-party kernel code. `mvn17` is a separate first-party launcher applying the
same explicit OpenJDK profile to Maven and to the JVMs that Maven starts.

The ledger project is first-party Apache-2.0 source. Its POM downloads Gson
2.15.0 (Apache-2.0) at runtime and JUnit 6.1.3 (EPL-2.0) for tests. They remain
separate Java dependencies with their original JAR licenses and POM metadata.
JUnit is not included in the packaged service's runtime library directory.
