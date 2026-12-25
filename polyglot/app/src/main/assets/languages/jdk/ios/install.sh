# iOS: OpenJDK 25 from Debian, with HotSpot's JIT. lxl gives the server VM JIT memory (executable at the
# program's address, written through an alias; polyglot/ios/docs/jvm.md). Debian's own libjvm.so uses x18, which
# iOS clears on thread switches, so the server VM comes from a build of the same Debian source with x18 reserved
# (polyglot/ios/jvm/, release jvm-<version>-r18.2 of the public mirror dervarex/polyglot-ios). It only fits the
# Debian version it was built from: for another one Java stays on Zero (the interpreter). Zero stays installed
# (`java -zero`), and is the default until the server VM is in place: dpkg's scripts run java during the install.
v=25
cfg=/etc/java-$v-openjdk/jvm-$(dpkg --print-architecture).cfg
jh=/usr/lib/jvm/java-$v-openjdk-$ARCH
JIT_FOR=25.0.5.1+2-1~deb13u1
JIT_URL=https://github.com/dervarex/polyglot-ios/releases/download/jvm-25.0.5.1-r18.2/libjvm-r18.tar.gz
JIT_SHA256=87a11aeefd6f3ae92eca044223f25e87cd77c69cca7e9243e0e27be08d8f146b
zero_first() {
  mkdir -p "$(dirname "$cfg")"
  printf '%s\n' '# Polyglot for iOS: Zero (interpreter) is the default; the JIT VMs cannot run here.' \
    '-zero KNOWN' '-server IGNORE' '-client IGNORE' > "$cfg"
}
zero_first_server_known() {   # the server VM is in place but did not start: Zero first, java -server tries it
  printf '%s\n' '# Polyglot for iOS: the JIT VM did not start here; Zero (interpreter) first, java -server tries the JIT' \
    '-zero KNOWN' '-server KNOWN' '-client IGNORE' > "$cfg"
}
server_first() {
  printf '%s\n' '# Polyglot for iOS: HotSpot built with x18 reserved (JIT through lxl); java -zero: the interpreter' \
    '-server KNOWN' '-zero KNOWN' '-client IGNORE' > "$cfg"
}
[ -f "$jh/lib/server/libjvm.so.debian" ] || zero_first   # (dpkg keeps an existing conffile: --force-confold in 99polyglot)
if ! apt_install "openjdk-$v-jre-zero" "openjdk-$v-jdk-headless"; then
  zero_first   # in case dpkg put its own in place: Zero first, then let the failed scripts run again
  dpkg --configure -a
  apt-get -y -f install
fi
have=$(dpkg-query -W -f='${Version}' "openjdk-$v-jre-headless")
if [ "$have" = "$JIT_FOR" ]; then
  mark="$jh/lib/server/polyglot-jit.sha256"   # which build is in place (a newer one replaces it)
  if [ "$(cat "$mark" 2>/dev/null)" != "$JIT_SHA256" ]; then
    fetch "$JIT_URL" /tmp/libjvm-r18.tar.gz
    echo "$JIT_SHA256  /tmp/libjvm-r18.tar.gz" | sha256sum -c -
    # Debian's files moved aside (dpkg-divert), so an apt upgrade cannot put them back over these
    for f in libjvm.so classes.jsa classes_nocoops.jsa classes_coh.jsa classes_nocoops_coh.jsa; do
      [ -e "$jh/lib/server/$f.debian" ] ||
        dpkg-divert --quiet --local --rename --divert "$jh/lib/server/$f.debian" --add "$jh/lib/server/$f"
    done
    tar xzf /tmp/libjvm-r18.tar.gz -C "$jh"
    rm -f /tmp/libjvm-r18.tar.gz
    echo "$JIT_SHA256" > "$mark"
  fi
  apt-mark hold "openjdk-$v-jre-headless" "openjdk-$v-jdk-headless" "openjdk-$v-jre-zero" >/dev/null
  server_first
else
  echo "No JIT build for openjdk-$v-jre-headless $have (there is one for $JIT_FOR): Java runs with Zero, the interpreter."
  zero_first
fi
. ./install.sh   # pg-jvm-dep (its apt_install of the JDK finds it installed)
if ! java -version; then   # (on this device: lxl's JIT memory comes from the debugger)
  [ -f "$jh/lib/server/libjvm.so.debian" ] && zero_first_server_known || zero_first
  echo "The JIT VM did not start here: Java uses Zero, the interpreter (java -server tries the JIT again)."
  java -version
fi
