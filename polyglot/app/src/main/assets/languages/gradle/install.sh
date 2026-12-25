V=9.9.4
fetch "https://services.gradle.org/distributions/gradle-$V-bin.zip" /tmp/gradle.zip
rm -rf /opt/gradle-$V && unzip -q /tmp/gradle.zip -d /opt && rm /tmp/gradle.zip
ln -sfn /opt/gradle-$V /opt/gradle
ln -sf /opt/gradle/bin/gradle /usr/local/bin/gradle
# No background daemons: every build process ends with its command (proot ends all of them).
mkdir -p /root/.gradle
cat > /root/.gradle/gradle.properties <<'P'
org.gradle.daemon=false
org.gradle.console=plain
kotlin.compiler.execution.strategy=in-process
kotlin.daemon.enabled=false
P
