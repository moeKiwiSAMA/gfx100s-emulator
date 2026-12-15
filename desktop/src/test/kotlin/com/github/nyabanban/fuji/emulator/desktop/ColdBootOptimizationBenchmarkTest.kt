package com.github.nyabanban.fuji.emulator.desktop

import com.github.nyabanban.fuji.emulator.api.DisplayPort
import com.github.nyabanban.fuji.emulator.api.DmaMemory
import com.github.nyabanban.fuji.emulator.catalog.AddressCatalog
import com.github.nyabanban.fuji.emulator.runtime.Formats
import org.junit.jupiter.api.Assumptions.assumeTrue
import org.junit.jupiter.api.Tag
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.io.TempDir
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.StandardCopyOption
import kotlin.test.assertEquals
import kotlin.test.assertTrue

/**
 * End-to-end cold-boot & post-OOBE first-LiveView latency benchmark on unmodified stock GFX100S 2.13.
 *
 * Opt-in full firmware benchmark via `FUJI_RUN_COLD_BOOT_BENCH=1` or `-Dfuji.perf.runColdBoot=true`.
 */
class ColdBootOptimizationBenchmarkTest {

    private fun copyDirectory(source: Path, target: Path) {
        Files.walk(source).use { stream ->
            stream.forEach { src ->
                val rel = source.relativize(src)
                val dst = target.resolve(rel)
                if (Files.isDirectory(src)) {
                    Files.createDirectories(dst)
                } else {
                    Files.createDirectories(dst.parent)
                    Files.copy(src, dst, StandardCopyOption.REPLACE_EXISTING)
                }
            }
        }
    }

    private fun overlayWorktreeStage(repo: Path, workRoot: Path) {
        val compDst = workRoot.resolve("runtime/compoments")
        if (Files.isDirectory(compDst)) {
            val compDirs = listOf("components", "lenses").map { repo.resolve(it) }.filter { Files.isDirectory(it) }
            for (parent in compDirs) {
                Files.list(parent).use { mods ->
                    mods.forEach { mod ->
                        val libs = mod.resolve("build/libs")
                        if (Files.isDirectory(libs)) {
                            Files.list(libs).use { jars ->
                                jars.filter {
                                    val name = it.fileName.toString()
                                    name.endsWith(".jar") && !name.contains("-sources") && !name.contains("-javadoc")
                                }.forEach { jar ->
                                    val dstJar = compDst.resolve(jar.fileName)
                                    if (Files.isRegularFile(dstJar)) {
                                        Files.copy(jar, dstJar, StandardCopyOption.REPLACE_EXISTING)
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        val nativeDst = workRoot.resolve("runtime/native")
        val nativeLibs = listOf(
            repo.resolve(".tools/dynarmic-v1/build-linux/libfuji_dynarmic.so"),
            repo.resolve(".tools/audio-bridge/build-linux/libfuji_audio.so"),
            repo.resolve(".tools/render-bridge/build-linux/libfuji_render.so"),
            repo.resolve(".tools/vulkan-optics/build-linux/libfuji_vulkan_optics.so"),
            repo.resolve(".tools/isp-simd/build-linux/libfuji_isp_simd.so"),
            repo.resolve(".tools/codec-bridge/build-linux/libfuji_codec.so"),
            repo.resolve(".tools/gamepad-bridge/build-linux/libfuji_gamepad.so"),
        )
        if (Files.isDirectory(nativeDst)) {
            for (lib in nativeLibs) {
                if (Files.isRegularFile(lib)) {
                    Files.copy(lib, nativeDst.resolve(lib.fileName), StandardCopyOption.REPLACE_EXISTING)
                }
            }
        }
    }

    private fun readU32(rt: EmulatorRuntime, addr: Long): Int = rt.owner.submit {
        val mem = rt.host.ports.find("cpu.memory", DmaMemory::class.java) ?: return@submit -1
        val buf = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN)
        mem.read(addr, buf)
        buf.getInt(0)
    }.join()

    private fun captureMainStats(rt: EmulatorRuntime): Triple<Long, Int, Int> = rt.owner.submit {
        val display = rt.host.ports.find("display.main", DisplayPort::class.java)
            ?: return@submit Triple(0L, 0, 0)
        val w = display.width
        val h = display.height
        if (w <= 0 || h <= 0) return@submit Triple(display.sequence, 0, 0)
        val pixels = IntArray(w * h)
        display.copyArgb(pixels)
        var nonBlack = 0
        val colors = HashSet<Int>(128)
        for (p in pixels) {
            val rgb = p and 0x00FFFFFF
            if (rgb != 0) nonBlack++
            if (colors.size < 64) colors.add(rgb)
        }
        Triple(display.sequence, nonBlack, colors.size)
    }.join()

    private fun stepVirtualTicks(rt: EmulatorRuntime, deltaTicks: Long, batchSteps: Int = 512) {
        val target = rt.telemetry.virtualTick + deltaTicks
        while (rt.telemetry.virtualTick < target) {
            val keepGoing = rt.owner.submit {
                var i = 0
                while (i < batchSteps && !rt.session.isSocPoweredOff) {
                    if (!rt.session.stepFast()) return@submit false
                    if (rt.telemetry.virtualTick >= target) return@submit true
                    i++
                }
                !rt.session.isSocPoweredOff
            }.join()
            if (!keepGoing) break
        }
    }

    private fun tapButton(rt: EmulatorRuntime, key: String, holdTicks: Long, settleTicks: Long) {
        rt.owner.submit { rt.host.patchLatestDirect("buttons", mapOf(key to true), persistToDisk = false) }.join()
        stepVirtualTicks(rt, holdTicks)
        rt.owner.submit { rt.host.patchLatestDirect("buttons", mapOf(key to false), persistToDisk = false) }.join()
        stepVirtualTicks(rt, settleTicks)
    }

    @Test
    fun bundledAndCompiledCatalogLoadsRemainConsistentAndFast() {
        val repo = Path.of(System.getProperty("componentProjectRoot"))
        val compiledJson = repo.resolve("catalog/compiled/catalog.json")
        assumeTrue(Files.isRegularFile(compiledJson), "Requires catalog/compiled/catalog.json")

        val t0 = System.nanoTime()
        val first = AddressCatalog.load(compiledJson)
        val coldMs = (System.nanoTime() - t0) / 1_000_000.0

        val t1 = System.nanoTime()
        val second = AddressCatalog.load(compiledJson)
        val warmMs = (System.nanoTime() - t1) / 1_000_000.0

        val bundled = AddressCatalog.bundled()
        assertEquals(first.artifactSha256, second.artifactSha256)
        assertEquals(first.artifactSha256, bundled.artifactSha256)
        assertEquals(first.windows.size, second.windows.size)
        assertTrue(warmMs < 250.0, "Expected warm AddressCatalog.load < 250ms, took ${"%.2f".format(warmMs)}ms (cold=${"%.2f".format(coldMs)}ms)")
    }

    @Test
    @Tag("perf")
    fun benchmarkColdBootOobeAndPostOobeFirstLiveView(@TempDir tempRoot: Path) {
        assumeTrue(
            System.getenv("FUJI_RUN_COLD_BOOT_BENCH") == "1" || java.lang.Boolean.getBoolean("fuji.perf.runColdBoot"),
            "Set FUJI_RUN_COLD_BOOT_BENCH=1 or -Dfuji.perf.runColdBoot=true to run cold-boot benchmark",
        )
        val repo = Path.of(System.getProperty("componentProjectRoot"))
        val stagedRoot = listOfNotNull(
            (System.getProperty("fuji.releaseStageDir") ?: System.getenv("FUJI_RELEASE_STAGE_DIR"))
                ?.takeIf { it.isNotBlank() }?.let(Path::of),
            repo.resolve("build/release-stage/linux-x86_64"),
            repo.parent?.resolve("fuji-emulator-gfx100s/build/release-stage/linux-x86_64"),
            repo.parent?.parent?.resolve("fuji-emulator-gfx100s/build/release-stage/linux-x86_64"),
        ).firstOrNull {
            Files.isDirectory(it) &&
                Files.isRegularFile(it.resolve("configs/emulator.yaml")) &&
                (Files.isRegularFile(it.resolve("runtime/templates/factory-flash/nor-flash-2.13.bin")) ||
                    Files.isRegularFile(it.resolve("flash/nor-flash.bin")))
        }
        assumeTrue(stagedRoot != null, "Requires staged Linux release bundle")

        val workRoot = tempRoot.resolve("cold-boot-bench")
        copyDirectory(checkNotNull(stagedRoot), workRoot)
        overlayWorktreeStage(repo, workRoot)
        // Ensure fresh factory OOBE state for Boot #1
        Files.deleteIfExists(workRoot.resolve("flash/nor-flash.bin"))

        val compiledCatalogPath = workRoot.resolve("configs/catalog.compiled.json")
        val catColdStart = System.nanoTime()
        val cat1 = AddressCatalog.load(compiledCatalogPath)
        val catColdMs = (System.nanoTime() - catColdStart) / 1_000_000.0
        val catWarmStart = System.nanoTime()
        val cat2 = AddressCatalog.load(compiledCatalogPath)
        val catWarmMs = (System.nanoTime() - catWarmStart) / 1_000_000.0
        assertEquals(cat1.artifactSha256, cat2.artifactSha256)

        val rawConfig = Formats.read(workRoot.resolve("configs/emulator.yaml"))
        // Uncapped execution measures true host CPU + initialization + optics wall-clock latency
        val config = rawConfig + ("realTimePacer" to false)

        // ==================== BOOT #1: Fresh Factory NOR -> OOBE (0x0421) -> First LiveView (0x0100) ====================
        val boot1StartNs = System.nanoTime()
        val boot1RuntimeInitMs: Double
        val boot1SessionInitMs: Double
        val boot1CpuToOobeMs: Double
        val boot1TotalToOobeMs: Double
        var boot1OobeConfirmToLvMs = -1.0
        var boot1OobeConfirmVirtualMs = -1.0
        var boot1LvProfilerText = ""

        EmulatorRuntime(workRoot, config, telemetryDisabled = true).use { rt ->
            val afterRtNs = System.nanoTime()
            boot1RuntimeInitMs = (afterRtNs - boot1StartNs) / 1_000_000.0

            rt.owner.submit { rt.session.initialize() }.join()
            val afterInitNs = System.nanoTime()
            boot1SessionInitMs = (afterInitNs - afterRtNs) / 1_000_000.0

            // Step until first visible OOBE Language screen (scr == 0x0421 and non-black LCD)
            var oobeLit = false
            val maxBoot1Deadline = System.currentTimeMillis() + 90_000L
            while (System.currentTimeMillis() < maxBoot1Deadline) {
                stepVirtualTicks(rt, 8_000_000L, batchSteps = 1024)
                val scr = readU32(rt, 0x01CC6424L)
                if (scr == 0x0421) {
                    val (seq, nonBlack, _) = captureMainStats(rt)
                    if (seq >= 1L && nonBlack > 100_000) {
                        oobeLit = true
                        break
                    }
                }
            }
            val afterOobeNs = System.nanoTime()
            boot1CpuToOobeMs = (afterOobeNs - afterInitNs) / 1_000_000.0
            boot1TotalToOobeMs = (afterOobeNs - boot1StartNs) / 1_000_000.0
            assertTrue(oobeLit, "Boot #1 must reach lit OOBE Language screen 0x0421")

            // Advance through OOBE screens up to Start Application [OK] END (0x0482)
            stepVirtualTicks(rt, 15_000_000L)
            tapButton(rt, "menu", 5_000_000L, 45_000_000L)
            if (readU32(rt, 0x01CC6424L) == 0x0423) {
                tapButton(rt, "down", 5_000_000L, 25_000_000L)
                tapButton(rt, "down", 5_000_000L, 25_000_000L)
                tapButton(rt, "menu", 5_000_000L, 45_000_000L)
            }
            if (readU32(rt, 0x01CC6424L) == 0x0422) {
                tapButton(rt, "up", 4_000_000L, 12_000_000L)
                tapButton(rt, "menu", 5_000_000L, 45_000_000L)
            }
            assertEquals(0x0482, readU32(rt, 0x01CC6424L), "Expected OOBE Start Application screen 0x0482")

            // Phase B: Measure OOBE Confirm (MENU/OK on 0x0482) -> First Bright LiveView (0x0100, nonBlack > 150k, colors >= 40)
            val oobeConfirmStartTick = rt.telemetry.virtualTick
            rt.profiler.start(intervalMs = 5L)
            val oobeConfirmStartNs = System.nanoTime()
            rt.owner.submit { rt.host.patchLatestDirect("buttons", mapOf("menu" to true), persistToDisk = false) }.join()
            stepVirtualTicks(rt, 5_000_000L, batchSteps = 512)
            rt.owner.submit { rt.host.patchLatestDirect("buttons", mapOf("menu" to false), persistToDisk = false) }.join()

            var lvLit1 = false
            val lvDeadline1 = System.currentTimeMillis() + 90_000L
            while (System.currentTimeMillis() < lvDeadline1) {
                stepVirtualTicks(rt, 3_000_000L, batchSteps = 512)
                val scr = readU32(rt, 0x01CC6424L)
                if (scr == 0x0100) {
                    val (seq, nonBlack, colors) = captureMainStats(rt)
                    if (seq >= 1L && nonBlack > 150_000 && colors >= 40) {
                        lvLit1 = true
                        break
                    }
                }
            }
            val oobeConfirmEndNs = System.nanoTime()
            rt.profiler.stop()
            boot1OobeConfirmToLvMs = (oobeConfirmEndNs - oobeConfirmStartNs) / 1_000_000.0
            boot1OobeConfirmVirtualMs = (rt.telemetry.virtualTick - oobeConfirmStartTick) / 54_000.0
            boot1LvProfilerText = rt.profiler.formatTextReport()
            assertTrue(lvLit1, "Expected bright LiveView 0x0100 after OOBE confirmation")

            // Clean power-off so NOR Flash + Sub-MCU NVRAM persist OOBE completion for Boot #2
            rt.owner.submit { rt.host.patchLatestDirect("buttons", mapOf("power" to false), persistToDisk = false) }.join()
            for (chunk in 0 until 15) {
                if (rt.session.isSocPoweredOff) break
                stepVirtualTicks(rt, 30_000_000L, batchSteps = 1024)
            }
            assertTrue(rt.session.isSocPoweredOff, "Expected clean Sub-MCU power-off at end of Boot #1")
        }

        // ==================== BOOT #2: Configured NOR -> Direct First Bright LiveView (0x0100) ====================
        val boot2StartNs = System.nanoTime()
        val boot2RuntimeInitMs: Double
        val boot2SessionInitMs: Double
        val boot2CpuToLvMs: Double
        val boot2TotalToLvMs: Double
        var boot2ProfilerText = ""

        EmulatorRuntime(workRoot, config, telemetryDisabled = true).use { rt2 ->
            val afterRt2Ns = System.nanoTime()
            boot2RuntimeInitMs = (afterRt2Ns - boot2StartNs) / 1_000_000.0

            rt2.owner.submit { rt2.session.initialize() }.join()
            val afterInit2Ns = System.nanoTime()
            boot2SessionInitMs = (afterInit2Ns - afterRt2Ns) / 1_000_000.0

            rt2.profiler.start(intervalMs = 5L)
            var lvLit2 = false
            val maxBoot2Deadline = System.currentTimeMillis() + 90_000L
            while (System.currentTimeMillis() < maxBoot2Deadline) {
                stepVirtualTicks(rt2, 6_000_000L, batchSteps = 1024)
                val scr = readU32(rt2, 0x01CC6424L)
                if (scr == 0x0100) {
                    val (seq, nonBlack, colors) = captureMainStats(rt2)
                    if (seq >= 1L && nonBlack > 150_000 && colors >= 40) {
                        lvLit2 = true
                        break
                    }
                }
            }
            val afterLv2Ns = System.nanoTime()
            rt2.profiler.stop()
            boot2CpuToLvMs = (afterLv2Ns - afterInit2Ns) / 1_000_000.0
            boot2TotalToLvMs = (afterLv2Ns - boot2StartNs) / 1_000_000.0
            boot2ProfilerText = rt2.profiler.formatTextReport()
            assertTrue(lvLit2, "Boot #2 must skip OOBE directly to bright LiveView 0x0100")
        }

        println("================================================================================")
        println("[COLD-BOOT-BENCHMARK SUMMARY]")
        println(
            "  Catalog load     : cold=${"%.1f".format(catColdMs)} ms | warm=${"%.2f".format(catWarmMs)} ms",
        )
        println(
            "  Boot #1 -> OOBE  : total=${"%.1f".format(boot1TotalToOobeMs)} ms " +
                "(runtimeInit=${"%.1f".format(boot1RuntimeInitMs)} ms, " +
                "sessionInit=${"%.1f".format(boot1SessionInitMs)} ms, " +
                "guestBootToOobe=${"%.1f".format(boot1CpuToOobeMs)} ms)",
        )
        println(
            "  OOBE -> LiveView : wall=${"%.1f".format(boot1OobeConfirmToLvMs)} ms " +
                "(virtual=${"%.1f".format(boot1OobeConfirmVirtualMs)} ms)",
        )
        println(
            "  Boot #2 -> LV    : total=${"%.1f".format(boot2TotalToLvMs)} ms " +
                "(runtimeInit=${"%.1f".format(boot2RuntimeInitMs)} ms, " +
                "sessionInit=${"%.1f".format(boot2SessionInitMs)} ms, " +
                "guestBootToLv=${"%.1f".format(boot2CpuToLvMs)} ms)",
        )
        println("================================================================================")
        println("=== [PHASE B PROFILER: OOBE CONFIRM -> FIRST LIVEVIEW] ===\n$boot1LvProfilerText")
        println("=== [BOOT #2 PROFILER: POWER-ON -> FIRST LIVEVIEW] ===\n$boot2ProfilerText")
    }
}
