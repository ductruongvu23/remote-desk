// App Remote Desk cho Android TV / Google TV. Build: gradle -p android testDebugUnitTest assembleDebug
// (máy chưa có Android SDK thì dùng GitHub Actions: .github/workflows/android.yml).
// Bản phát hành: assembleRelease với RD_KEYSTORE (đường dẫn .jks) + RD_KS_PASS; khoá cố định nên cập nhật cài đè được.
plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "vn.vdt.remotedesk.tv"
    compileSdk = 35
    defaultConfig {
        applicationId = "vn.vdt.remotedesk.tv"
        minSdk = 26  // bắt chuột (pointer capture) có từ Android 8
        targetSdk = 35
        versionName = (findProperty("appVersion") as String?) ?: "1.0"
        // "1.6.0" -> 10600, khớp Proto.versionCode: Android chỉ cài đè bản có versionCode không nhỏ hơn
        versionCode = versionName!!.split(".").map { it.toIntOrNull() ?: 0 }.let { it.getOrElse(0) { 0 } * 10000 + it.getOrElse(1) { 0 } * 100 + it.getOrElse(2) { 0 } }.coerceAtLeast(1)
    }
    val ks = System.getenv("RD_KEYSTORE")
    signingConfigs {
        if (ks != null) create("rd") {
            storeFile = file(ks)
            storePassword = System.getenv("RD_KS_PASS")
            keyAlias = "remotedesk"
            keyPassword = System.getenv("RD_KS_PASS")
        }
    }
    buildTypes {
        getByName("release") {
            isMinifyEnabled = false
            signingConfig = signingConfigs.findByName("rd") ?: signingConfigs.getByName("debug")
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }
    testOptions { unitTests.isReturnDefaultValues = true }
}

dependencies {
    implementation("com.squareup.okhttp3:okhttp:4.12.0")  // WebSocket qua TLS: Android không có sẵn client WebSocket
    testImplementation("junit:junit:4.13.2")
}
