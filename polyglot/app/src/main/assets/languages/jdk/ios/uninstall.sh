v=25
jh=/usr/lib/jvm/java-$v-openjdk-$ARCH
apt-mark unhold "openjdk-$v-jre-headless" "openjdk-$v-jdk-headless" "openjdk-$v-jre-zero" >/dev/null 2>&1 || true
for f in libjvm.so classes.jsa classes_nocoops.jsa classes_coh.jsa classes_nocoops_coh.jsa; do   # (install.sh's diversions)
  if dpkg-divert --list "$jh/lib/server/$f" | grep -q .; then
    rm -f "$jh/lib/server/$f"
    dpkg-divert --quiet --local --rename --remove "$jh/lib/server/$f"
  fi
done
rm -f "$jh/lib/server/polyglot-jit.sha256"
apt_remove openjdk-25-jre-zero openjdk-25-jdk-headless openjdk-25-jre-headless
rm -f /usr/local/bin/pg-jvm-dep
