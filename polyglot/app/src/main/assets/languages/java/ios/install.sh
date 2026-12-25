# iOS: the JDK component brings OpenJDK with the Zero VM (an interpreter, no JIT). Maven only: Gradle's daemon and
# Eclipse JDT LS are far too slow interpreted, so the Gradle template and the language server are left out.
apt_install maven
mvn -v | head -1
