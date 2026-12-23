plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.plugin.compose")
}

android {
    namespace = "de.coffeeroast.app"
    compileSdk = 36

    defaultConfig {
        applicationId = "de.coffeeroast.app"
        minSdk = 26
        targetSdk = 36
        versionCode = 33
        versionName = "0.3.27"
        testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"
    }

    buildTypes {
        release {
            isMinifyEnabled = true
            isShrinkResources = true
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"))
        }
    }
    buildFeatures { compose = true; buildConfig = true }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    packaging { resources.excludes += "/META-INF/{AL2.0,LGPL2.1}" }
    sourceSets.getByName("test").resources.srcDir(rootProject.projectDir.parentFile.resolve("docs/protocol"))
}

val generateDeviceUiAsset by tasks.registering(Exec::class) {
    val repositoryRoot = rootProject.projectDir.parentFile
    val source = repositoryRoot.resolve("firmware/standalone-v2/web/device-ui.html")
    val catalog = repositoryRoot.resolve("firmware/standalone-v2/web/builtin-recipes.json")
    val generator = repositoryRoot.resolve("firmware/standalone-v2/tools/generate_device_web_ui.py")
    val output = project.projectDir.resolve("src/main/assets/device-ui.html")
    inputs.files(source, catalog, generator)
    outputs.file(output)
    commandLine(
        "python3", generator.absolutePath,
        "--source", source.absolutePath,
        "--catalog", catalog.absolutePath,
        "--output", output.absolutePath,
        "--html-only",
    )
    doLast {
        val html = output.readText()
        check("__BUILTIN_RECIPE_CATALOG__" !in html) { "Generated device UI still contains the recipe catalog placeholder" }
        listOf(
            "id=\"liveMass\"",
            "function batchMassLocked",
            "function queueLiveBatchMass",
            "api/v1/state",
            "api/v1/control/",
        ).forEach { marker -> check(marker in html) { "Generated device UI is missing required batch/control marker: $marker" } }
    }
}

tasks.named("preBuild") { dependsOn(generateDeviceUiAsset) }

kotlin { compilerOptions { jvmTarget.set(org.jetbrains.kotlin.gradle.dsl.JvmTarget.JVM_17) } }

dependencies {
    val composeBom = platform("androidx.compose:compose-bom:2026.06.00")
    implementation(composeBom)
    androidTestImplementation(composeBom)
    implementation("androidx.activity:activity-compose:1.13.0")
    implementation("androidx.compose.material3:material3")
    implementation("androidx.compose.material:material-icons-extended")
    implementation("androidx.compose.ui:ui-tooling-preview")
    implementation("androidx.lifecycle:lifecycle-runtime-compose:2.10.0")
    implementation("androidx.lifecycle:lifecycle-viewmodel-compose:2.10.0")
    implementation("androidx.core:core-ktx:1.17.0")
    implementation("org.jetbrains.kotlinx:kotlinx-coroutines-android:1.10.2")
    implementation("com.squareup.okhttp3:okhttp:5.1.0")
    debugImplementation("androidx.compose.ui:ui-tooling")
    testImplementation("junit:junit:4.13.2")
    testImplementation("org.jetbrains.kotlinx:kotlinx-coroutines-test:1.10.2")
    testImplementation("com.squareup.okhttp3:mockwebserver:5.1.0")
    testImplementation("org.json:json:20250517")
    testImplementation("com.networknt:json-schema-validator:1.5.8")
    androidTestImplementation("androidx.compose.ui:ui-test-junit4")
    androidTestImplementation("androidx.test.ext:junit:1.3.0")
    debugImplementation("androidx.compose.ui:ui-test-manifest")
}
