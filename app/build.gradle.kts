plugins {
    id("com.android.application")
}

android {
    namespace = "com.xcom.enforcer"
    compileSdk = 34
    ndkVersion = "25.2.9519653"

    defaultConfig {
        applicationId = "com.xcom.enforcer"
        minSdk = 23
        targetSdk = 34
        versionCode = 3
        versionName = "1.2"

        // Universal build: 32-bit phone, 64-bit phone, emulator/cloud.
        ndk {
            abiFilters += listOf("armeabi-v7a", "arm64-v8a", "x86_64")
        }
        externalNativeBuild {
            cmake {
                cppFlags += listOf("-std=c++17")
            }
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }
    splits {
        abi {
            isEnable = false
        }
    }
}

dependencies {
    implementation("androidx.appcompat:appcompat:1.6.1")
}
