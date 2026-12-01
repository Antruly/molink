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
        // 与桌面端同一个版本号：`chore(release)` 的批量替换会把这个字符串
        // 一起改掉（脚本按 "0.12.46" 全仓替换），所以这里不要再写死成别的。
        val appVersionName = "0.12.46"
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
