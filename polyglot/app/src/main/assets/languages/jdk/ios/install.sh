# iOS: no JIT. HotSpot's server VM writes machine code while it runs, and only the debugger may make memory
# executable. The Zero VM (openjdk-25-jre-zero) is a C++ interpreter that needs none. It becomes the default VM
# (first line of jvm.cfg) before anything runs java: ca-certificates-java's postinst does, during this install.
v=25
cfg=/etc/java-$v-openjdk/jvm-$(dpkg --print-architecture).cfg
zero_first() {
  mkdir -p "$(dirname "$cfg")"
  printf '%s\n' '# Polyglot for iOS: Zero (interpreter) is the default; the JIT VMs cannot run here.' \
    '-zero KNOWN' '-server IGNORE' '-client IGNORE' > "$cfg"
}
zero_first   # (dpkg keeps an existing conffile: Dpkg::Options --force-confold in /etc/apt/apt.conf.d/99polyglot)
if ! apt_install "openjdk-$v-jre-zero" "openjdk-$v-jdk-headless"; then
  zero_first   # in case dpkg put its own in place: Zero first, then let the failed scripts run again
  dpkg --configure -a
  apt-get -y -f install
fi
grep -q '^-zero KNOWN' "$cfg" || { zero_first; dpkg --configure -a; }
. ./install.sh   # pg-jvm-dep (its apt_install of the JDK finds it installed)
java -version
