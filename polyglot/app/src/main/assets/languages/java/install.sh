apt_install maven
V=1.64.0; T=202612071418  # needs Java 25
fetch "https://download.eclipse.org/jdtls/milestones/$V/jdt-language-server-$V-$T.tar.gz" /tmp/jdtls.tgz
rm -rf /opt/jdtls && mkdir -p /opt/jdtls && tar xzf /tmp/jdtls.tgz -C /opt/jdtls && rm /tmp/jdtls.tgz
cfg=config_linux; [ "$ARCH" = arm64 ] && [ -d /opt/jdtls/config_linux_arm ] && cfg=config_linux_arm
cat > /usr/local/bin/jdtls <<SH
#!/bin/sh
# Eclipse JDT language server; one workspace data folder per project
data="\$HOME/.cache/jdtls/\$(pwd | md5sum | cut -c1-12)"
mkdir -p "\$data"
exec java -Declipse.application=org.eclipse.jdt.ls.core.id1 -Dosgi.bundles.defaultStartLevel=4 \\
  -Declipse.product=org.eclipse.jdt.ls.core.product -Dlog.level=WARNING -Xms64m -Xmx\${JDTLS_XMX:-1G} -XX:+UseSerialGC \\
  --add-modules=ALL-SYSTEM --add-opens java.base/java.util=ALL-UNNAMED --add-opens java.base/java.lang=ALL-UNNAMED \\
  -jar /opt/jdtls/plugins/org.eclipse.equinox.launcher_*.jar -configuration /opt/jdtls/$cfg -data "\$data" "\$@"
SH
chmod 755 /usr/local/bin/jdtls
