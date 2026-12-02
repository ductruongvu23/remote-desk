// App Remote Desk cho Android TV / Google TV. Build: gradle -p android testDebugUnitTest assembleDebug
// (máy chưa có Android SDK thì dùng GitHub Actions: .github/workflows/android.yml).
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
        versionCode = 1
        versionName = (findProperty("appVersion") as String?) ?: "1.0"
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
