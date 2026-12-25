apt_install openjdk-25-jdk-headless
# pg-jvm-dep add|remove group:artifact[:version] : edits pom.xml or build.gradle(.kts) in the current folder
cat > /usr/local/bin/pg-jvm-dep <<'SH'
#!/bin/sh
set -e
op=$1; coord=$2
case "$coord" in *:*) ;; *) echo "Use group:artifact:version, e.g. com.google.code.gson:gson:2.11.0" >&2; exit 2 ;; esac
g=${coord%%:*}; rest=${coord#*:}; a=${rest%%:*}; v=""; [ "$rest" != "$a" ] && v=${rest#*:}
if [ -f pom.xml ]; then
  if [ "$op" = add ]; then
    [ -n "$v" ] || { echo "Maven needs a version: group:artifact:version" >&2; exit 2; }
    grep -q '</dependencies>' pom.xml || sed -i 's#</project>#  <dependencies>\n  </dependencies>\n</project>#' pom.xml
    sed -i "0,/<\/dependencies>/s##    <dependency>\n      <groupId>$g</groupId>\n      <artifactId>$a</artifactId>\n      <version>$v</version>\n    </dependency>\n  </dependencies>#" pom.xml
  else
    G="$g" A="$a" perl -0pi -e 's#\s*<dependency>\s*<groupId>\Q$ENV{G}\E</groupId>\s*<artifactId>\Q$ENV{A}\E</artifactId>.*?</dependency>##s' pom.xml
  fi
else
  f=build.gradle.kts; [ -f $f ] || f=build.gradle
  [ -f $f ] || { echo "No pom.xml or build.gradle(.kts) here" >&2; exit 2; }
  if [ "$op" = add ]; then
    grep -q '^dependencies *{' $f || printf '\ndependencies {\n}\n' >> $f
    if [ "$f" = build.gradle.kts ]; then line="    implementation(\"$coord\")"; else line="    implementation '$coord'"; fi
    sed -i "0,/^dependencies *{/s##dependencies {\n$line#" $f
  else
    sed -i "/[\"']$g:$a[:\"']/d" $f
  fi
fi
echo "$op $coord: done"
SH
chmod 755 /usr/local/bin/pg-jvm-dep
