#!/bin/bash
# dexpreopt.sh : compile /system's non-boot jars and APKs on the PC (stage 6, problem 6: first boot spent
# ~17 min verifying everything on the phone, and installd's long dexopts blocked system_server, s5-boot14).
# Uses the host dex2oat in the build container, against the stage 5 host-built boot image (BOOT, default
# aosp/out/hero-stage5/bootimg; the phone runs with -Xnorelocate, so the image is used at its base address),
# with the flags of the 7.1 build system's dex2oat-one-file (build/core/dex_preopt_libart.mk) and the
# arm1136jf-s variant. Output: OUT (default aosp/out/hero-stage6/odex)/system/<dir>/oat/arm/<name>.odex,
# where 7.1's OatFileAssistant looks for an odex next to its dex file. make-images.sh copies OUT in.
# Compiler filter per file (RAM is 193 MB; compiled code is file-backed and evictable, the JIT cache is not):
#   speed          the system_server jars and the apps that run from boot (SPEED_APPS)
#   interpret-only everything else: verified on the PC, nothing left to do on the phone
# env: BOOT, OUT, SPEED_APPS, JOBS (parallel dex2oat runs, default 6), DEX2OAT (default dex2oat32: the 64-bit
#      host dex2oat could not map the boot image at its base, "Failed to mmap at expected address")
set -eu
HERE=$(cd "$(dirname "$0")" && pwd); AOSP=$(readlink -f "${AOSP:?set AOSP to the android-7.1.2_r39 tree}")
P=$AOSP/out/target/product/generic_armv6; S=$P/system
BOOT=$(readlink -f "${BOOT:-$AOSP/out/hero-stage5/bootimg}"); OUT=$(readlink -m "${OUT:-$AOSP/out/hero-stage6/odex}")
# Stage 13 (D94, s13-r1/r2): speed for Launcher3, SystemUI, Settings and LatinIME too (+20 MB odex) changed nothing
# measurable (cold launches 7-18 s both ways, FallbackHome 111 vs 165 s, settle 185 vs 202 s): not adopted.
SPEED_APPS=${SPEED_APPS:-"HeroHome Calculator SettingsProvider HeroBench TeleService Telecom"}
SS="services ethernet-service wifi-service"
c(){ echo "/aosp/${1#$AOSP/}"; }
rm -rf "$OUT"; mkdir -p "$OUT"; L=$OUT/jobs.txt; : > "$L"
BOOTJARS=$(sed -n 's/.*export BOOTCLASSPATH //p' "$P/root/init.environ.rc" | tr ':' '\n')
job(){ # rel-path(under system) filter [classpath]
  local rel=$1 f=$2 cp=${3:-} dir base
  dir=$(dirname "$rel"); base=$(basename "$rel"); base=${base%.*}
  echo "$rel|$f|$(c "$S/$rel")|/system/$rel|$(c "$OUT/system/$dir/oat/arm/$base.odex")|$cp" >> "$L"; }
prev=""
for j in $SS; do job "framework/$j.jar" speed "$prev"; prev="${prev:+$prev:}/aosp/${S#$AOSP/}/framework/$j.jar"; done
for jar in "$S"/framework/*.jar; do
  n=$(basename "$jar" .jar); grep -qx "/system/framework/$n.jar" <<<"$BOOTJARS" && continue
  case " $SS " in *" $n "*) continue;; esac
  unzip -l "$jar" classes.dex >/dev/null 2>&1 && job "framework/$n.jar" interpret-only
done
for apk in "$S"/app/*/*.apk "$S"/priv-app/*/*.apk; do
  unzip -l "$apk" classes.dex >/dev/null 2>&1 || continue
  n=$(basename "$apk" .apk); f=interpret-only; case " $SPEED_APPS " in *" $n "*) f=speed;; esac
  job "${apk#$S/}" "$f"
done
echo "$(wc -l < "$L") files to compile"
cat > "$OUT/run.sh" <<EOF
#!/bin/bash
one(){ IFS='|' read -r rel f dex loc odex cp <<<"\$1"; mkdir -p "\$(dirname "\$odex")"
  t0=\$(date +%s%N)
  ANDROID_ROOT=/nonexistent ANDROID_DATA=/tmp ANDROID_LOG_TAGS="*:e" out/host/linux-x86/bin/${DEX2OAT:-dex2oat32} \
    --runtime-arg -Xms64m --runtime-arg -Xmx512m \${cp:+--runtime-arg -classpath --runtime-arg \$cp} \
    --boot-image=$(c "$BOOT")/boot.art --dex-file=\$dex --dex-location=\$loc --oat-file=\$odex \
    --android-root=$(c "$S") --instruction-set=arm --instruction-set-variant=arm1136jf-s \
    --instruction-set-features=default --runtime-arg -Xnorelocate --no-generate-debug-info \
    --abort-on-hard-verifier-error --no-inline-from=core-oj.jar --compiler-filter=\$f -j2 \
    > "\$odex.log" 2>&1; rc=\$?
  echo "\$rel \$f rc=\$rc \$(( (\$(date +%s%N) - t0) / 1000000 ))ms \$(stat -c%s "\$odex" 2>/dev/null)"; }
export -f one
xargs -a $(c "$L") -d '\n' -P ${JOBS:-6} -I{} bash -c 'one "\$1"' _ {}
EOF
chmod +x "$OUT/run.sh"
"$HERE/docker/run.sh" "$(c "$OUT")/run.sh" | sort | tee "$OUT/results.txt"
bad=$(grep -vc ' rc=0 ' "$OUT/results.txt" || true); echo "failed: $bad"; du -sh "$OUT/system"
