import java.util.Properties
import java.security.MessageDigest

plugins {
    id("com.android.application")
}

val repo: File = rootDir.resolve("../..").canonicalFile
val deps: File = repo.resolve("android/deps/out")  // android/deps/build_deps.sh
// FFmpeg: android/deps/build_ffmpeg.sh's (with the Opus decoder) when it's built, else android/deps/out's (as the CMake build)
val ffmpeg: File = repo.resolve("android/deps/ffmpeg").let { if (it.resolve("lib/libswresample.so").exists()) it else deps }
fun depLib(name: String): File = (if (name.startsWith("libav") || name.startsWith("libsw")) ffmpeg else deps).resolve("lib/$name")
val gen = layout.buildDirectory.dir("generated/totkrecompandroid")
// The release key: outside the repository, in ~/.totkrecompandroid/keystore.properties (storeFile, storePassword, keyAlias,
// keyPassword); without it, release builds are signed with the debug key
val releaseKey: File = File(System.getProperty("user.home"), ".totkrecompandroid/keystore.properties")
// Qualcomm's QNN SDK (AI Engine Direct), for S2NSR / S2NFG on the NPU: -PtotkQnn=<SDK root> or the environment's
// QNN_SDK_ROOT; off without it. With it the APK has the helper, libs2nsr.so (android/s2nsr), and the SDK's runtime in
// assets/qnn/ (totkQnnAssets)
val qnn: String = providers.gradleProperty("totkQnn").orElse(providers.environmentVariable("QNN_SDK_ROOT")).getOrElse("")
// S2NSR's and S2NFG's trained weights (s2nsr.ndsw, s2nfg.nfgw; tools/s2nsr_train.py, tools/s2nfg_train.py):
// -PtotkNpuWeights=<folder> or the environment's TOTK_NPU_WEIGHTS puts the ones in it into assets/npu/, with totkQnn only.
// They are trained on the game's own frames: the folder is outside the repository
val npuWeights: String =
    providers.gradleProperty("totkNpuWeights").orElse(providers.environmentVariable("TOTK_NPU_WEIGHTS")).getOrElse("")

android {
    namespace = "com.totkrecompandroid"
    compileSdk = 36
    ndkVersion = "30.0.16248370"

    defaultConfig {
        applicationId = "com.totkrecompandroid"
        minSdk = 30
        targetSdk = 36
        versionCode = 22
        versionName = "0.6.1-beta"
        ndk {
            abiFilters += "arm64-v8a"
        }
        buildConfigField("boolean", "TOTK_QNN", qnn.isNotEmpty().toString())
        externalNativeBuild {
            cmake {
                arguments += "-DQNN_SDK_ROOT=${qnn.replace('\\', '/')}"
                arguments += "-DTOTK_GEN_DIR=${gen.get().asFile.resolve("inc").absolutePath.replace('\\', '/')}"
                // Lossless Scaling frame generation (runtime/nvn/vulkan/lsfg, GPL-3.0-or-later): in by default, which makes the
                // APK GPL-3.0-or-later (NOTICE.md); -PtotkLsfg=false builds without it
                val lsfg = providers.gradleProperty("totkLsfg").getOrElse("true") != "false"
                arguments += "-DTOTK_LSFG=${if (lsfg) "ON" else "OFF"}"
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.30.4"
        }
    }

    buildFeatures {
        buildConfig = true
    }

    sourceSets {
        getByName("main") {
            java.srcDirs("src/main/java", deps.resolve("java"))  // (SDL's Java side, the same version as libSDL3.so)
            jniLibs.srcDirs(gen.get().asFile.resolve("jniLibs"))
            assets.srcDirs(gen.get().asFile.resolve("assets"))
            res.srcDirs("src/main/res", gen.get().asFile.resolve("res"))
        }
    }

    // aapt's default without "<dir>_*": the game code's builder needs Python's folders named _* (zipfile/_path, ...)
    androidResources {
        ignoreAssetsPattern = "!.svn:!.git:!.ds_store:!*.scc:.*:!CVS:!thumbs.db:!picasa.ini:!*~"
    }

    packaging {
        jniLibs {
            useLegacyPackaging = true  // adrenotools loads its hooks from nativeLibraryDir
            pickFirsts += listOf("**/libSDL3.so", "**/libshaderc_shared.so", "**/libavcodec.so", "**/libavformat.so",
                                 "**/libavutil.so", "**/libswscale.so", "**/libswresample.so")
        }
    }

    signingConfigs {
        if (releaseKey.exists()) create("release") {
            val p = Properties().apply { releaseKey.inputStream().use { load(it) } }
            storeFile = file(p.getProperty("storeFile"))
            storePassword = p.getProperty("storePassword")
            keyAlias = p.getProperty("keyAlias")
            keyPassword = p.getProperty("keyPassword")
        }
    }

    buildTypes {
        getByName("release") {
            isMinifyEnabled = false
            signingConfig = signingConfigs.findByName("release") ?: signingConfigs.getByName("debug")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}

// What the native build and the APK need: the SMAA shader as a C string (smaa_hlsl.inc),
// the prebuilt libraries, and the shipped resources (the start screen's font, the icon).
val prepareTotkRecompAndroid by tasks.registering {
    val smaa = repo.resolve("third_party/smaa/SMAA.hlsl")
    val font = repo.resolve("third_party/fonts/Baloo2/Baloo2-SemiBold.ttf")
    val icon = repo.resolve("assets/artwork/totk-zonai-icon-v1.png")
    val background = repo.resolve("assets/artwork/hyrule-sky-islands-background-v1.png")
    val touchSkin = repo.resolve("assets/artwork/zonai-touch-atlas-v1.png")
    val touchActions = repo.resolve("assets/artwork/zonai-touch-actions-v1.png")
    val logo = repo.resolve("assets/artwork/totkdroid-logo-v1.png")
    val sums = repo.resolve("assets/romfs-143.sums")  // (Settings > Files > Check: runtime/romfs_sums.h)
    // the menus' TOTKDroid Zonai Mobile UI (runtime/ui/ui_theme.mm; design/mobile-menu-v2): Karla (OFL) in five weights,
    // the line icons' atlas and the Zonai icons (Image Gen) cut into an atlas
    val karla = listOf("Regular", "Medium", "Text", "SemiBold", "Bold").map { repo.resolve("third_party/fonts/Karla/Karla-$it.ttf") }
    val uiIcons = repo.resolve("assets/artwork/ui-icons-zonai-v1@3x.png")
    val zonaiIcons = repo.resolve("assets/artwork/ui-icons-zonai-generated-v1@3x.png")
    val libs = listOf("libSDL3.so", "libshaderc_shared.so", "libavcodec.so", "libavformat.so", "libavutil.so", "libswscale.so",
                      "libswresample.so")  // (libavcodec's Opus decoder needs libswresample)
    inputs.files(smaa, font, icon, background, touchSkin, touchActions, logo, sums, uiIcons, zonaiIcons)
    inputs.files(karla)
    inputs.files(libs.map { depLib(it) }.filter { it.exists() })
    if (deps.resolve("gen").exists()) inputs.dir(deps.resolve("gen"))  // (the game code's builder, below)
    inputs.property("gameBuilder", project.findProperty("totk.gameBuilder")?.toString() ?: "false")
    inputs.files(listOf("tools/gen.py", "tools/lifter.py", "tools/analyze.py", "tools/nso.py", "tools/passes.py", "tools/patches.py",
                        "tools/simd_c.py", "tools/gamelib_entry.c", "runtime/cpu.h",
                        "runtime/simd.h", "runtime/simd_fp.h", "runtime/gamelib.h", "runtime/hle/hle_symbols.txt").map { repo.resolve(it) })
    val hotLists = repo.resolve("tools").listFiles { f -> f.name.matches(Regex("hot_functions_\\d+\\.txt")) }?.toList() ?: listOf()
    inputs.files(hotLists)
    outputs.dir(gen)
    doLast {
        val out = gen.get().asFile
        // CR dropped, non-ASCII bytes as '?', backslashes and quotes escaped, every line a "...\n" literal
        val bytes = smaa.readBytes().filter { it != '\r'.code.toByte() }.map { if (it < 0) '?'.code.toByte() else it }
        val lines = String(bytes.toByteArray(), Charsets.US_ASCII).split('\n').let { if (it.last().isEmpty()) it.dropLast(1) else it }
        val inc = lines.joinToString("") { "\"" + it.replace("\\", "\\\\").replace("\"", "\\\"") + "\\n\"\n" }
        out.resolve("inc").mkdirs()
        out.resolve("inc/smaa_hlsl.inc").writeText(inc)
        for (lib in libs)  // (FFmpeg's only once android/deps/build_ffmpeg.sh made them)
            if (depLib(lib).exists()) depLib(lib).copyTo(out.resolve("jniLibs/arm64-v8a/$lib"), overwrite = true)
        font.copyTo(out.resolve("assets/res/Baloo2-SemiBold.ttf"), overwrite = true)
        deps.resolve("fonts/DejaVuSans.ttf").copyTo(out.resolve("assets/res/DejaVuSans.ttf"), overwrite = true)
        icon.copyTo(out.resolve("assets/res/icon.png"), overwrite = true)
        background.copyTo(out.resolve("assets/res/launcher-background.png"), overwrite = true)
        touchSkin.copyTo(out.resolve("assets/res/zonai-touch-atlas.png"), overwrite = true)
        touchActions.copyTo(out.resolve("assets/res/zonai-touch-actions.png"), overwrite = true)
        logo.copyTo(out.resolve("assets/res/launcher-logo.png"), overwrite = true)
        sums.copyTo(out.resolve("assets/res/romfs-143.sums"), overwrite = true)
        for (f in karla) f.copyTo(out.resolve("assets/res/${f.name}"), overwrite = true)
        uiIcons.copyTo(out.resolve("assets/res/ui-icons@3x.png"), overwrite = true)
        zonaiIcons.copyTo(out.resolve("assets/res/ui-icons-zonai@3x.png"), overwrite = true)
        icon.copyTo(out.resolve("res/mipmap-xxxhdpi/ic_launcher.png"), overwrite = true)
        // the game code's builder (docs/las/ANDROID-PORT.md, Fase 6; android/deps/build_gen_deps.sh): its programs and
        // libraries as native libraries (Android runs binaries only from nativeLibraryDir), the rest as assets/gen
        // (runtime/gamebuild.c; unpacked by TOTKRecompAndroidActivity). Not packaged since 2026-10-30: TOTK runs the
        // game's own code (runtime/native.c), nothing to build - ~240 MB (zig alone 172 MB) out of the APK and the
        // phone. -Ptotk.gameBuilder=true packages it again (the recompiled game, LARECOMP_NATIVE=0).
        val g = deps.resolve("gen")
        val withBuilder = project.findProperty("totk.gameBuilder")?.toString() == "true"
        if (!withBuilder) {  // (the generated folder outlives builds: what an earlier one packaged goes)
            out.resolve("assets/gen").deleteRecursively()
            out.resolve("assets/gen.id").delete()
            for (n in listOf("libzig.so", "libpymain.so", "libpython3.14.so") + ((g.resolve("lib").listFiles() ?: arrayOf())
                     .filter { it.name.endsWith(".so") }.map { it.name }))
                out.resolve("jniLibs/arm64-v8a/$n").delete()
        }
        if (withBuilder && g.resolve("zig/libzig.so").exists()) {
            val jni = out.resolve("jniLibs/arm64-v8a")
            for (f in listOf(g.resolve("zig/libzig.so"), g.resolve("python/libpymain.so"), g.resolve("python/libpython3.14.so")) +
                     (g.resolve("lib").listFiles() ?: arrayOf()).filter { it.name.endsWith(".so") })
                f.copyTo(jni.resolve(f.name), overwrite = true)
            val a = out.resolve("assets/gen")
            a.deleteRecursively()
            g.resolve("python/lib").copyRecursively(a.resolve("python/lib"), overwrite = true)
            g.resolve("site").copyRecursively(a.resolve("site"), overwrite = true)
            g.resolve("zig/lib").copyRecursively(a.resolve("zig/lib"), overwrite = true)
            for (n in listOf("gen.py", "lifter.py", "analyze.py", "nso.py", "passes.py", "patches.py", "simd_c.py"))
                repo.resolve("tools/$n").copyTo(a.resolve("tools/$n"), overwrite = true)
            for (n in listOf("cpu.h", "simd.h", "simd_fp.h", "gamelib.h"))
                repo.resolve("runtime/$n").copyTo(a.resolve("gamelib-src/$n"), overwrite = true)
            repo.resolve("tools/gamelib_entry.c").copyTo(a.resolve("gamelib-src/gamelib_entry.c"), overwrite = true)
            repo.resolve("runtime/hle/hle_symbols.txt").copyTo(a.resolve("gamelib-src/hle_symbols.txt"), overwrite = true)
            // (runtime/gamebuild.c hot / cold: only these functions at -O1, one list per game version; not part of the
            // game code's id)
            for (f in hotLists) f.copyTo(a.resolve("gamelib-src/${f.name}"), overwrite = true)
            val digest = MessageDigest.getInstance("SHA-256")
            val buffer = ByteArray(65536)
            for (f in a.walkTopDown().filter { it.isFile }.sortedBy { it.relativeTo(a).invariantSeparatorsPath }) {
                digest.update(f.relativeTo(a).invariantSeparatorsPath.toByteArray(Charsets.UTF_8))
                digest.update(0.toByte())
                digest.update(f.length().toString().toByteArray(Charsets.US_ASCII))
                digest.update(0.toByte())
                f.inputStream().use { input ->
                    while (true) {
                        val n = input.read(buffer)
                        if (n < 0) break
                        digest.update(buffer, 0, n)
                    }
                }
            }
            out.resolve("assets/gen.id").writeText(digest.digest().joinToString("") { "%02x".format(it.toInt() and 255) })
        }
    }
}
tasks.named("preBuild") { dependsOn(prepareTotkRecompAndroid) }
tasks.matching { it.name.startsWith("configureCMake") || it.name.startsWith("buildCMake") }.configureEach {
    dependsOn(prepareTotkRecompAndroid)
}

// QNN's runtime from the SDK named by totkQnn into assets/qnn/, with the SDK's licence: Hexagon v73 (8 Gen 2), v75
// (8 Gen 3), v79 (8 Elite) and v81 (8 Elite Gen 5), the ones S2nsr.HEXAGON names. Nothing without totkQnn
if (qnn.isNotEmpty()) {
    val hexagon = listOf("73", "75", "79", "81")
    val names = listOf("libQnnHtp.so", "libQnnHtpPrepare.so") +
        hexagon.flatMap { listOf("libQnnHtpV${it}Stub.so", "libQnnHtpV${it}Skel.so") }
    val out = layout.buildDirectory.dir("generated/totkqnn/assets")
    val totkQnnAssets = tasks.register<Sync>("totkQnnAssets") {
        from(File(qnn, "lib/aarch64-android")) {
            include("libQnnHtp.so", "libQnnHtpPrepare.so")
            hexagon.forEach { include("libQnnHtpV${it}Stub.so") }
        }
        hexagon.forEach { v -> from(File(qnn, "lib/hexagon-v$v/unsigned")) { include("libQnnHtpV${v}Skel.so") } }
        from(File(qnn)) { include("LICENSE.pdf"); rename { "QNN-LICENSE.pdf" } }
        rename { if (it.endsWith(".so")) "$it.qnn" else it }  // (AGP stores .so assets as they are: .so.qnn is deflated)
        into(out.map { it.dir("qnn") })
        doLast {
            val missing = names.filter { !destinationDir.resolve("$it.qnn").exists() }
            if (missing.isNotEmpty())
                throw GradleException("totkQnn=$qnn lacks ${missing.joinToString()} (lib/aarch64-android, lib/hexagon-v*/unsigned)")
        }
    }
    android.sourceSets.getByName("main").assets.srcDir(out.get().asFile)
    tasks.named("preBuild") { dependsOn(totkQnnAssets) }
    if (npuWeights.isNotEmpty()) {
        // (checked here, not in the task: Gradle skips a copy that finds no files)
        val found = listOf("s2nsr.ndsw", "s2nfg.nfgw").filter { File(npuWeights, it).isFile }
        if (found.isEmpty()) throw GradleException("totkNpuWeights=$npuWeights has neither s2nsr.ndsw nor s2nfg.nfgw")
        logger.lifecycle("NPU weights in the APK: ${found.joinToString()}")
        val weightsOut = layout.buildDirectory.dir("generated/totknpu/assets")
        val totkNpuAssets = tasks.register<Sync>("totkNpuAssets") {
            from(File(npuWeights)) { include(found) }
            into(weightsOut.map { it.dir("npu") })
        }
        android.sourceSets.getByName("main").assets.srcDir(weightsOut.get().asFile)
        tasks.named("preBuild") { dependsOn(totkNpuAssets) }
    }
}
