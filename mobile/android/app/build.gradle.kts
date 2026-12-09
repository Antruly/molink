plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.molink.remote"
    compileSdk = 34

    defaultConfig {
        applicationId = "com.molink.remote"
        minSdk = 24
        targetSdk = 34
        // 版本号只有一个来源：发布时由 release 工作流按 tag 传入 -PmolinkVersion，
        // 本地直接 assemble 时退回下面这个常量（CI 的 versions 任务会比对它）。
        // 不要在别处再写死版本号。
        val appVersionName =
            (project.findProperty("molinkVersion") as String?) ?: "0.12.199"
        // versionCode 由三段版本号算出来，必须单调递增：major*10000 + minor*100 + patch
        val appVersionCode = appVersionName.split(".").let { parts ->
            parts[0].toInt() * 10000 + parts[1].toInt() * 100 + parts[2].toInt()
        }
        versionCode = appVersionCode
        versionName = appVersionName
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro",
            )
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }

    buildFeatures {
        buildConfig = true
    }
}

dependencies {
    implementation("androidx.core:core-ktx:1.13.1")
    implementation("androidx.appcompat:appcompat:1.7.0")
    implementation("androidx.activity:activity-ktx:1.9.0")

    // HostTarget and TouchGestures are plain Kotlin, so the URL builder and
    // the gesture mapping run as JVM tests (no device needed).
    testImplementation("junit:junit:4.13.2")
}
