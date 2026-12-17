#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Run against locally provisioned Java and Minecraft inputs. Use Mesa's headless software renderer.
set -euo pipefail
root=$(cd "$(dirname "$0")/../../.." && pwd)
cd "$root"
: "${JAVA_HOME:?set JAVA_HOME to a JDK 17 directory}"
client=${MINECRAFT_CLIENT_CACHEDIR:-${BF_DIR:-"$root/Bf"}/minecraft-cache/client}
test -f "$client/client.jar"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
python3 -B - "$JAVA_HOME" "$client/libraries" "$work/terrain.jar" <<'PY'
from pathlib import Path
import sys
from tools import hmcl_image
hmcl_image.ninja_build.require_unlocked(hmcl_image.ROOT)
Path(sys.argv[3]).write_bytes(hmcl_image.build_terrain_agent(Path(sys.argv[1]), Path(sys.argv[2])))
PY
tests="$root/integration/hmcl/terrain/tests"
client=$(realpath "$client")
classpath="$work/terrain.jar:$client/client.jar"
while IFS= read -r -d '' lib; do
    classpath+=":$lib"
done < <(find -L "$client/libraries" -name '*.jar' -print0)
cd "$work"
mkdir extratest classes natives tmp
"$JAVA_HOME/bin/javac" -proc:none -cp "$classpath" -d extratest "$tests/RealShader.java"
"$JAVA_HOME/bin/javac" --add-exports=java.base/jdk.internal.org.objectweb.asm=ALL-UNNAMED \
    -proc:none -cp "$classpath" -d classes "$tests/"*Test.java
cc -fPIC -shared -I"$JAVA_HOME/include" -I"$JAVA_HOME/include/linux" "$tests/egl.c" -l:libEGL.so.1 -o egl.so
export LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe EGL_PLATFORM=surfaceless MESA_SHADER_CACHE_DISABLE=true
run_case() {
    "$JAVA_HOME/bin/java" -Xverify:all --add-exports=java.base/jdk.internal.org.objectweb.asm=ALL-UNNAMED \
        -Djava.io.tmpdir="$work/tmp" -Dorg.lwjgl.system.SharedLibraryExtractPath="$work/natives" \
        -javaagent:"$work/terrain.jar" -cp "$work/classes:$classpath" "$@"
}
for test in PlayerLoadTest UploadBudgetTest SnapshotTest AnimationTest; do
    run_case "xjdepth.$test"
done
run_case xjdepth.HybridTest small-lists
# Force the large-scene branch on compact fixtures that exercise occlusion.
for test in HybridTest TransparencyTest UnknownTest; do
    run_case -Dxjdepth.directLimit=0 "xjdepth.$test"
done
