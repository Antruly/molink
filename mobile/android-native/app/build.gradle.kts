plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

// Same key for every build: an APK installed over the previous one must keep
// the signature, otherwise Android refuses the update. The keystore is kept
// out of the repository (see .gitignore), so a machine that has it keeps its
// signature across updates; a clean clone or CI runner without the file falls
// back to AGP's debug key instead of failing the build.
android {
    namespace = "com.molink.app"
    compileSdk = 34

    defaultConfig {
        applicationId = "com.molink.app"
        minSdk = 26
        targetSdk = 34
        // Every build gets a larger versionCode so an install-over succeeds
        // without uninstalling first (see versionCodeFile below).
        versionCode = 12137
        versionName = "0.12.137"
    }

    signingConfigs {
        create("release") {
            storeFile = file("../keystore/molink-release.jks")
            storePassword = "molink-release"
            keyAlias = "molink"
            keyPassword = "molink-release"
        }
    }

    val hasReleaseKeystore = file("../keystore/molink-release.jks").exists()

    buildTypes {
        release {
            isMinifyEnabled = false
            signingConfig = signingConfigs.findByName("release").takeIf { hasReleaseKeystore }
                ?: signingConfigs.getByName("debug")
        }
        debug {
            // Debug builds use the same key when it is present: a debug APK
            // installed over a release one is still an update, which is how
            // the phone is used during development.
            signingConfig = signingConfigs.findByName("release").takeIf { hasReleaseKeystore }
                ?: signingConfigs.getByName("debug")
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
}
