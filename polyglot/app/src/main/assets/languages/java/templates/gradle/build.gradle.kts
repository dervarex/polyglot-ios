plugins {
    application
}

repositories {
    mavenCentral()
}

dependencies {
    testImplementation("org.junit.jupiter:junit-jupiter:5.11.4")
    testRuntimeOnly("org.junit.platform:junit-platform-launcher")
}

java {
    toolchain { languageVersion.set(JavaLanguageVersion.of(25)) }
}

application {
    mainClass.set("com.example.App")
}

tasks.test {
    useJUnitPlatform()
    testLogging { events("passed", "failed") }
}
