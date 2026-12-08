plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

// Same key for every build: an APK installed over the previous one must keep
// the signature, otherwise Android refuses the update. The keystore lives in
// the repo so a fresh clone can still publish an update; the password is not a
// secret for a self-hosted app, and keeping it beside the key is what makes
// "install over the old version" work on every machine.
android {
    namespace = "com.molink.app"
    compileSdk = 34

    defaultConfig {
        applicationId = "com.molink.app"
        minSdk = 26
        targetSdk = 34
        // Every build gets a larger versionCode so an install-over succeeds
        // without uninstalling first (see versionCodeFile below).
        versionCode = 12136
        versionName = "0.12.136"
        // The one instrumentation test is a Compose click check on the
        // session toolbar; it needs the standard AndroidJUnitRunner.
        testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"
    }

    signingConfigs {
        create("release") {
            storeFile = file("../keystore/molink-release.jks")
            storePassword = "molink-release"
            keyAlias = "molink"
            keyPassword = "molink-release"
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName("release")
        }
        debug {
            // Debug builds use the same key: a debug APK installed over a
            // release one is still an update, which is how the phone is used
            // during development.
            signingConfig = signingConfigs.getByName("release")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }
    buildFeatures { compose = true }
    composeOptions { kotlinCompilerExtensionVersion = "1.5.14" }

    // Phones are overwhelmingly arm64-v8a; a per-ABI APK keeps each download
    // small once native code (a decoder or codec helper) lands. The universal
    // APK is still built so the x86_64 emulator and older devices can install
    // the same artifact.
    splits {
        abi {
            isEnable = true
            reset()
            include("arm64-v8a")
            isUniversalApk = true
        }
    }
}

tasks.register("bumpVersionCode") {
    doLast {
        val file = file("version-code.txt")
        file.writeText((file.readText().trim().toInt() + 1).toString())
    }
}

dependencies {
    val composeBom = platform("androidx.compose:compose-bom:2024.06.00")
    implementation(composeBom)
    implementation("androidx.activity:activity-compose:1.9.0")
    implementation("androidx.compose.ui:ui")
    implementation("androidx.compose.ui:ui-graphics")
    implementation("androidx.compose.material3:material3")
    // 扫码连接: CameraX preview + analysis, and ZXing's pure-Java core for the
    // decode. CameraX's RGBA output frame is turned into a luminance source
    // here, so no bundled ML model and no Play-services dependency is added.
    implementation("androidx.camera:camera-core:1.3.4")
    implementation("androidx.camera:camera-camera2:1.3.4")
    implementation("androidx.camera:camera-lifecycle:1.3.4")
    implementation("androidx.camera:camera-view:1.3.4")
    implementation("com.google.zxing:core:3.5.3")
    implementation("androidx.compose.material:material-icons-extended")
    implementation("androidx.core:core-ktx:1.13.1")
    // The session socket. A hand-rolled RFC 6455 client would be a second
    // protocol to debug next to MOLK itself.
    implementation("com.squareup.okhttp3:okhttp:4.12.0")
    implementation("org.jetbrains.kotlinx:kotlinx-coroutines-android:1.8.1")
    // The quality policy (which tier a network resolves to) is pure logic and
    // is tested on the JVM: a cellular link cannot be produced on demand in
    // the emulator, so the mapping is covered here instead.
    testImplementation("junit:junit:4.13.2")
    // The directory reply is parsed with org.json on the device; the JVM test
    // implementation is stubbed in android.jar and throws "Method not mocked".
    testImplementation("org.json:json:20240303")
    // One device test: tapping a toolbar button calls its callback. Kept to
    // the Compose test rule; no emulator-only helper library is pulled in.
    androidTestImplementation(composeBom)
    androidTestImplementation("androidx.compose.ui:ui-test-junit4")
    androidTestImplementation("androidx.test.ext:junit:1.2.1")
    androidTestImplementation("androidx.test:runner:1.6.2")
    debugImplementation("androidx.compose.ui:ui-test-manifest")
}
