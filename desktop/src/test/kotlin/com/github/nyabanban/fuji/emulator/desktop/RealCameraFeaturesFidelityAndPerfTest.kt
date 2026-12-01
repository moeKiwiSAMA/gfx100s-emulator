package com.github.nyabanban.fuji.emulator.desktop

import com.github.nyabanban.fuji.emulator.api.DisplayPort
import com.github.nyabanban.fuji.emulator.api.DmaMemory
import com.github.nyabanban.fuji.emulator.api.Imx461ExposurePort
import com.github.nyabanban.fuji.emulator.api.StatefulComponent
import com.github.nyabanban.fuji.emulator.runtime.Formats
import org.junit.jupiter.api.Assumptions.assumeTrue
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.io.TempDir
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.StandardCopyOption
import javax.imageio.ImageIO
import kotlin.math.abs
import kotlin.math.sqrt
import kotlin.test.assertEquals
import kotlin.test.assertTrue

/**
 * Comprehensive live GFX100S 2.13 (`GXUP0004.DAT`) Real-Camera Functional Fidelity +
 * Uncapped Performance Audit & Regression Suite covering:
 * 1. Film Simulations (`PROVIA`, `VELVIA`, `CLASSIC CHROME`, `CLASSIC Neg.`, `ETERNA`,
 *    `ETERNA BLEACH BYPASS`, `ACROS` STD/Ye/R/G, `SEPIA`) across LiveView, 102MP Still JPEG,
 *    and Movie Recording + Grain / Color Chrome uncapped perf.
 * 2. Optical Filter System (`ND`, `VND`, `GND`, `Black Mist`, `Star`, `UV`, `Bokeh Mask`,
 *    Multi-filter Stack, Bypass) across AE (`P`) / Manual (`M`), LiveView, 102MP JPEG, Movie,
 *    and uncapped `AsyncPerfProfiler` throughput.
 * 3. Real-camera controls (`PASM`, `EV Comp`, `Aspect Ratio 4:3/3:2/16:9/1:1/65:24`,
 *    `RAW Lossless/Uncompressed + JPEG`, `F-Log / Zebra`, `IBIS + Gyro`).
 */
class RealCameraFeaturesFidelityAndPerfTest {

    private data class ColorMetrics(
        val width: Int,
        val height: Int,
        val nonBlack: Int,
        val meanLuma: Double,
        val stdLuma: Double,
        val meanChroma: Double,
        val meanSat: Double,
        val meanR: Double,
        val meanG: Double,
        val meanB: Double,
    )

    private data class PatchRgb(val r: Double, val g: Double, val b: Double) {
        val luma: Double get() = 0.299 * r + 0.587 * g + 0.114 * b
        val chroma: Double get() = maxOf(r, maxOf(g, b)) - minOf(r, minOf(g, b))
    }

    private data class PerfSample(
        val label: String,
        val wallSec: Double,
        val deltaVSec: Double,
        val speedRatio: Double,
        val displayFrames: Long,
        val lvFps: Double,
        val topHotspots: String,
    )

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
        val compDir = repo.resolve("build/emulator/compoments")
        val dstCompDir = workRoot.resolve("runtime/compoments")
        if (Files.isDirectory(compDir)) {
            Files.list(compDir).use { stream ->
                stream.filter { Files.isRegularFile(it) && it.fileName.toString().endsWith(".jar") }
                    .forEach { jar ->
                        val dst = dstCompDir.resolve(jar.fileName)
                        Files.createDirectories(dst.parent)
                        Files.copy(jar, dst, StandardCopyOption.REPLACE_EXISTING)
                    }
            }
        }
        val emuYaml = repo.resolve("tools/release/emulator-release-linux.yaml")
        if (Files.isRegularFile(emuYaml)) {
            Files.copy(emuYaml, workRoot.resolve("configs/emulator.yaml"), StandardCopyOption.REPLACE_EXISTING)
        }
        val catalogJson = repo.resolve("catalog/compiled/catalog.json")
        if (Files.isRegularFile(catalogJson)) {
            Files.copy(catalogJson, workRoot.resolve("configs/catalog.compiled.json"), StandardCopyOption.REPLACE_EXISTING)
        }
        val compConfigs = repo.resolve("tools/release/component-configs")
        if (Files.isDirectory(compConfigs)) {
            copyDirectory(compConfigs, workRoot.resolve("configs/components"))
        }
    }

    private fun resolveStagedRoot(): Path {
        val repo = Path.of(System.getProperty("componentProjectRoot"))
        return (System.getProperty("fuji.releaseStageDir") ?: System.getenv("FUJI_RELEASE_STAGE_DIR"))
            ?.takeIf { it.isNotBlank() }
            ?.let(Path::of)
            ?: repo.resolve("build/release-stage/linux-x86_64")
    }

    private fun assumeAuditEnabled() {
        assumeTrue(
            System.getenv("FUJI_RUN_FEATURES_FIDELITY_AUDIT") == "1" ||
                System.getProperty("fuji.runFeaturesFidelityAudit") == "1",
            "Set FUJI_RUN_FEATURES_FIDELITY_AUDIT=1 to run the live GFX100S 2.13 feature fidelity & perf audit",
        )
    }

    private fun prepareWorkRoot(tempRoot: Path, name: String): Path {
        assumeAuditEnabled()
        val repo = Path.of(System.getProperty("componentProjectRoot"))
        val stagedRoot = resolveStagedRoot()
        assumeTrue(
            Files.isDirectory(stagedRoot) && Files.isRegularFile(stagedRoot.resolve("configs/emulator.yaml")),
            "Requires staged release at $stagedRoot",
        )
        val workRoot = tempRoot.resolve(name)
        copyDirectory(stagedRoot, workRoot)
        overlayWorktreeStage(repo, workRoot)
        Files.deleteIfExists(workRoot.resolve("runtime/compoments/power-peer/submcu-nvram.json"))
        val slot1Dcim = workRoot.resolve("runtime/compoments/sdcard-reader/sd-card-slot-1/DCIM")
        if (Files.isDirectory(slot1Dcim)) {
            Files.walk(slot1Dcim).sorted(Comparator.reverseOrder()).forEach { Files.deleteIfExists(it) }
        }
        return workRoot
    }

    private fun stepVirtualTicks(rt: EmulatorRuntime, deltaTicks: Long, maxWallMs: Long = 120_000L) {
        val target = rt.telemetry.virtualTick + deltaTicks
        val deadline = System.nanoTime() + maxWallMs * 1_000_000L
        while (rt.telemetry.virtualTick < target && System.nanoTime() < deadline) {
            val keepGoing = rt.owner.submit {
                var i = 0
                while (i < 1024 && rt.telemetry.virtualTick < target && !rt.session.isSocPoweredOff) {
                    if (!rt.session.stepFast()) return@submit false
                    i++
                }
                rt.displayBridge.publishAll(rt.host.ports)
                !rt.session.isSocPoweredOff
            }.join()
            if (!keepGoing) break
        }
    }

    private fun stepVirtualMs(rt: EmulatorRuntime, deltaMs: Long, maxWallMs: Long = 120_000L) =
        stepVirtualTicks(rt, deltaMs * 54_000L, maxWallMs)

    private fun patchComp(rt: EmulatorRuntime, id: String, settings: Map<String, Any>) {
        rt.owner.submit {
            rt.host.patchLatestDirect(id, settings, persistToDisk = false)
        }.join()
    }

    private fun compState(rt: EmulatorRuntime, id: String): Map<String, Any?> = rt.owner.submit {
        rt.host.components().single { it.descriptor.id == id }.component.state()
    }.join()

    private fun readU32(rt: EmulatorRuntime, addr: Long): Int = rt.owner.submit {
        val mem = requireNotNull(rt.host.ports.find("cpu.memory", DmaMemory::class.java))
        val buf = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN)
        mem.read(addr, buf)
        buf.flip()
        buf.int
    }.join()

    private fun readU8(rt: EmulatorRuntime, addr: Long): Int = rt.owner.submit {
        val mem = requireNotNull(rt.host.ports.find("cpu.memory", DmaMemory::class.java))
        val buf = ByteBuffer.allocate(1)
        mem.read(addr, buf)
        buf.flip()
        buf.get().toInt() and 0xFF
    }.join()

    private fun tapButton(rt: EmulatorRuntime, key: String, holdMs: Long = 85L, settleMs: Long = 300L) {
        patchComp(rt, "buttons", mapOf(key to true))
        stepVirtualMs(rt, holdMs)
        patchComp(rt, "buttons", mapOf(key to false))
        stepVirtualMs(rt, settleMs)
    }

    private fun bootToStillLiveView(rt: EmulatorRuntime) {
        rt.owner.submit { rt.session.initialize() }.join()
        stepVirtualTicks(rt, 620_000_000L)
        tapButton(rt, "menu", 95L, 750L)
        tapButton(rt, "down", 95L, 420L)
        tapButton(rt, "down", 95L, 420L)
        tapButton(rt, "menu", 95L, 750L)
        tapButton(rt, "up", 85L, 280L)
        tapButton(rt, "menu", 95L, 750L)
        tapButton(rt, "menu", 95L, 700L)
        for (i in 0 until 40) {
            val scr = readU32(rt, 0x01CC6424L)
            val m = captureDisplayMetrics(rt)
            if (scr in listOf(0x0100, 0x0102) && m.nonBlack > 150_000) break
            stepVirtualMs(rt, 300L)
        }
        patchComp(rt, "soc-gpio", mapOf("focusMode" to "MF"))
        patchComp(rt, "cmos", mapOf("sourceKind" to "optical-scene", "sourceFile" to "scene://depth-studio", "loop" to true))
        patchComp(rt, "lens", mapOf("template" to "gf45-100", "focalLengthMm" to 63.0, "aperture" to 4.0, "focusDistanceM" to 2.5))
        stepVirtualMs(rt, 900L)
    }

    private fun ensureMenuOpen(rt: EmulatorRuntime): Boolean {
        for (attempt in 0 until 5) {
            val scr = readU32(rt, 0x01CC6424L)
            if (scr in 0x0400..0x04FF) return true
            if (scr !in listOf(0x0100, 0x0102)) tapButton(rt, "back", 85L, 300L)
            tapButton(rt, "menu", 90L, 420L)
            if (readU32(rt, 0x01CC6424L) in 0x0400..0x04FF) return true
        }
        return readU32(rt, 0x01CC6424L) in 0x0400..0x04FF
    }

    private fun returnToStillHud(rt: EmulatorRuntime) {
        for (i in 0 until 8) {
            val scr = readU32(rt, 0x01CC6424L)
            if (scr == 0x0100 || scr == 0x0102) return
            if (i < 4) tapButton(rt, "shutterHalf", 75L, 320L) else tapButton(rt, "back", 85L, 300L)
        }
    }

    private fun captureDisplayPixels(rt: EmulatorRuntime): Triple<Int, Int, IntArray> = rt.owner.submit {
        val d = requireNotNull(rt.host.ports.find("display.main", DisplayPort::class.java))
        val w = d.width
        val h = d.height
        val px = IntArray(w * h)
        d.copyArgb(px)
        Triple(w, h, px)
    }.join()

    private fun analyzeArgbRegion(
        px: IntArray,
        w: Int,
        h: Int,
        x0Frac: Double = 0.25,
        y0Frac: Double = 0.25,
        x1Frac: Double = 0.75,
        y1Frac: Double = 0.75,
        stride: Int = 2,
    ): ColorMetrics {
        var nonBlack = 0
        for (p in px) if ((p and 0x00FFFFFF) != 0) nonBlack++
        val x0 = (w * x0Frac).toInt().coerceIn(0, w - 1)
        val x1 = (w * x1Frac).toInt().coerceIn(x0 + 1, w)
        val y0 = (h * y0Frac).toInt().coerceIn(0, h - 1)
        val y1 = (h * y1Frac).toInt().coerceIn(y0 + 1, h)
        var count = 0L
        var lumaSum = 0.0
        var lumaSqSum = 0.0
        var chromaSum = 0.0
        var satSum = 0.0
        var rSum = 0.0
        var gSum = 0.0
        var bSum = 0.0
        var y = y0
        while (y < y1) {
            val row = y * w
            var x = x0
            while (x < x1) {
                val p = px[row + x]
                val r = (p ushr 16) and 0xFF
                val g = (p ushr 8) and 0xFF
                val b = p and 0xFF
                val luma = 0.299 * r + 0.587 * g + 0.114 * b
                val mx = maxOf(r, maxOf(g, b))
                val mn = minOf(r, minOf(g, b))
                val chroma = (mx - mn).toDouble()
                val sat = if (mx > 0) (chroma * 100.0) / mx else 0.0
                lumaSum += luma
                lumaSqSum += luma * luma
                chromaSum += chroma
                satSum += sat
                rSum += r
                gSum += g
                bSum += b
                count++
                x += stride
            }
            y += stride
        }
        val n = count.coerceAtLeast(1L).toDouble()
        val meanL = lumaSum / n
        val stdL = sqrt((lumaSqSum / n - meanL * meanL).coerceAtLeast(0.0))
        return ColorMetrics(
            width = w,
            height = h,
            nonBlack = nonBlack,
            meanLuma = meanL,
            stdLuma = stdL,
            meanChroma = chromaSum / n,
            meanSat = satSum / n,
            meanR = rSum / n,
            meanG = gSum / n,
            meanB = bSum / n,
        )
    }

    private fun captureDisplayMetrics(
        rt: EmulatorRuntime,
        x0Frac: Double = 0.25,
        y0Frac: Double = 0.25,
        x1Frac: Double = 0.75,
        y1Frac: Double = 0.75,
    ): ColorMetrics {
        val (w, h, px) = captureDisplayPixels(rt)
        return analyzeArgbRegion(px, w, h, x0Frac, y0Frac, x1Frac, y1Frac, stride = 2)
    }

    /** Samples Macbeth 24-patch chart from depth-studio (row 2 col 0=Blue, col 1=Green, col 2=Red). */
    private fun sampleMacbethPatchesArgb(px: IntArray, w: Int, h: Int): List<PatchRgb> = List(24) { idx ->
        val cx = ((81.0 + 32.3 * (idx % 6)) * w / 325.0).toInt().coerceIn(2, w - 3)
        val cy = ((70.0 + 21.1 * (idx / 6)) * h / 244.0).toInt().coerceIn(2, h - 3)
        var r = 0.0
        var g = 0.0
        var b = 0.0
        var n = 0
        for (dy in -2..2) {
            val row = (cy + dy) * w
            for (dx in -2..2) {
                val p = px[row + cx + dx]
                r += (p ushr 16) and 0xFF
                g += (p ushr 8) and 0xFF
                b += p and 0xFF
                n++
            }
        }
        PatchRgb(r / n, g / n, b / n)
    }

    private fun analyzeJpeg(
        file: Path,
        x0Frac: Double = 0.25,
        y0Frac: Double = 0.25,
        x1Frac: Double = 0.75,
        y1Frac: Double = 0.75,
    ): Pair<ColorMetrics, List<PatchRgb>> {
        val (fullW, fullH, img) = ImageIO.createImageInputStream(file.toFile()).use { input ->
            val reader = ImageIO.getImageReaders(input).next()
            try {
                reader.input = input
                val fw = reader.getWidth(0)
                val fh = reader.getHeight(0)
                val params = reader.defaultReadParam
                val sub = if (fw > 2048) 8 else 1
                params.setSourceSubsampling(sub, sub, 0, 0)
                Triple(fw, fh, reader.read(0, params))
            } finally {
                reader.dispose()
            }
        }
        val w = img.width
        val h = img.height
        val px = IntArray(w * h)
        img.getRGB(0, 0, w, h, px, 0, w)
        val m = analyzeArgbRegion(px, w, h, x0Frac, y0Frac, x1Frac, y1Frac, stride = 1)
            .copy(width = fullW, height = fullH)
        val patches = sampleMacbethPatchesArgb(px, w, h)
        return m to patches
    }

    private fun listDcimFiles(workRoot: Path): Map<String, Path> {
        val dcim = workRoot.resolve("runtime/compoments/sdcard-reader/sd-card-slot-1/DCIM")
        if (!Files.isDirectory(dcim)) return emptyMap()
        val out = LinkedHashMap<String, Path>()
        Files.walk(dcim).use { s ->
            s.filter { Files.isRegularFile(it) && !it.fileName.toString().startsWith(".") }
                .sorted()
                .forEach { out[dcim.relativize(it).toString()] = it }
        }
        return out
    }

    private fun fireStillAndWait(rt: EmulatorRuntime, workRoot: Path, label: String): Pair<Path?, Double> {
        val existing = listDcimFiles(workRoot).keys
        val t0 = System.nanoTime()
        patchComp(rt, "buttons", mapOf("shutterHalf" to true))
        stepVirtualMs(rt, 360L)
        patchComp(rt, "buttons", mapOf("shutterFull" to true))
        stepVirtualMs(rt, 240L)
        patchComp(rt, "buttons", mapOf("shutterHalf" to false, "shutterFull" to false))
        var stable = 0
        var prevSizes = emptyMap<String, Long>()
        for (poll in 0 until 45) {
            stepVirtualMs(rt, 350L)
            val added = listDcimFiles(workRoot).filterKeys { it !in existing }
            val sizes = added.mapValues { Files.size(it.value) }
            stable = if (sizes.isNotEmpty() && sizes == prevSizes) stable + 1 else 0
            prevSizes = sizes
            if (stable >= 2 && readU8(rt, 0x01CBFCA2L) == 0 && readU32(rt, 0x01CC6424L) in listOf(0x0100, 0x0102)) {
                break
            }
        }
        val wallSec = (System.nanoTime() - t0) / 1e9
        val jpg = listDcimFiles(workRoot).filterKeys { it !in existing }.values.firstOrNull { it.toString().endsWith(".JPG", true) }
        println("[AUDIT][STILL][$label] jpg=${jpg?.fileName} wall=${"%.2f".format(wallSec)}s")
        return jpg to wallSec
    }

    private fun profileUncappedWindow(rt: EmulatorRuntime, label: String, virtualMs: Long = 1500L): PerfSample {
        rt.profiler.reset()
        rt.profiler.start(intervalMs = 10L)
        val seq0 = rt.owner.submit { requireNotNull(rt.host.ports.find("display.main", DisplayPort::class.java)).sequence }.join()
        val tick0 = rt.telemetry.virtualTick
        val t0 = System.nanoTime()
        stepVirtualMs(rt, virtualMs)
        val wallSec = (System.nanoTime() - t0) / 1e9
        val tick1 = rt.telemetry.virtualTick
        val seq1 = rt.owner.submit { requireNotNull(rt.host.ports.find("display.main", DisplayPort::class.java)).sequence }.join()
        rt.profiler.stop()
        val report = rt.profiler.formatTextReport()
        val deltaVSec = (tick1 - tick0) / 54_000_000.0
        val ratio = if (wallSec > 0.0) deltaVSec / wallSec else 0.0
        val frames = (seq1 - seq0).coerceAtLeast(0L)
        val fps = if (wallSec > 0.0) frames / wallSec else 0.0
        val hotspots = report.lines()
            .filter { line ->
                val t = line.trim()
                t.startsWith("[FUJI-PROFILER") ||
                    t.startsWith("Top ") ||
                    (t.contains("%") && (t.contains("com.github") || t.contains("native") || t.contains("Thread") || t.contains("fuji")))
            }
            .take(12)
            .joinToString("\n    ") { it.trim() }
        val sample = PerfSample(label, wallSec, deltaVSec, ratio, frames, fps, hotspots)
        println(
            "[AUDIT][PERF][$label] wall=${"%.2f".format(wallSec)}s vSec=${"%.2f".format(deltaVSec)}s " +
                "speed=${"%.2f".format(ratio)}x lvFrames=$frames lvFps=${"%.1f".format(fps)}\n    $hotspots",
        )
        return sample
    }

    @Test
    fun auditFilmSimulationsAcrossLiveViewStillJpegAndMovie(@TempDir tempRoot: Path) {
        val workRoot = prepareWorkRoot(tempRoot, "audit-filmsim")
        val config = LinkedHashMap(Formats.read(workRoot.resolve("configs/emulator.yaml"))).apply {
            put("realTimePacer", false)
        }
        EmulatorRuntime(workRoot, config, telemetryDisabled = true).use { rt ->
            bootToStillLiveView(rt)
            // Let AE settle
            stepVirtualMs(rt, 1200L)

            // Navigate to I.Q. P1 R3 (FILM SIMULATION)
            var currentIdx = 0 // starts on idx=0 PROVIA

            fun selectFilmSim(targetIdx: Int, subIdx: Int? = null) {
                assertTrue(ensureMenuOpen(rt), "Failed to open MENU")
                if (currentIdx == 0 && readU32(rt, 0x01CC6424L) == 0x0311) {
                    // First time entering menu: R0 IMAGE SIZE -> R3 FILM SIMULATION
                    // On subsequent opens, menu remembers R3 FILM SIMULATION!
                }
                tapButton(rt, "menu", 85L, 320L) // open FILM SIMULATION list
                val delta = targetIdx - currentIdx
                if (delta > 0) repeat(delta) { tapButton(rt, "down", 75L, 210L) }
                else if (delta < 0) repeat(-delta) { tapButton(rt, "up", 75L, 210L) }
                currentIdx = targetIdx
                if (subIdx != null) {
                    tapButton(rt, "menu", 85L, 300L) // enter ACROS/MONO filter submenu
                    // Note: cursor inside submenu starts at current subIdx or 0; to be deterministic we track subIdx separately
                    repeat(subIdx) { tapButton(rt, "down", 75L, 210L) }
                    tapButton(rt, "menu", 85L, 320L)
                } else {
                    tapButton(rt, "menu", 85L, 320L)
                }
                returnToStillHud(rt)
                stepVirtualMs(rt, 600L)
            }

            data class FilmSimSample(val lv: ColorMetrics, val lvPatches: List<PatchRgb>, val jpg: ColorMetrics?, val jpgPatches: List<PatchRgb>?)

            // Sample PROVIA first before opening menu
            fun dumpFilmSim(name: String, captureStill: Boolean): FilmSimSample {
                val (w, h, px) = captureDisplayPixels(rt)
                val lv = analyzeArgbRegion(px, w, h)
                val lvPatches = sampleMacbethPatchesArgb(px, w, h)
                // Depth-studio Macbeth row 2 (indices 12..17): Blue=12, Green=13, Red=14
                val lvB = lvPatches[12]
                val lvG = lvPatches[13]
                val lvR = lvPatches[14]
                val cp = compState(rt, "soc-isp")["colorPipeline"]
                println(
                    "[AUDIT][FILMSIM][LV][$name] luma=${"%.1f".format(lv.meanLuma)} std=${"%.1f".format(lv.stdLuma)} " +
                        "chroma=${"%.2f".format(lv.meanChroma)} sat=${"%.1f".format(lv.meanSat)} " +
                        "RGB=(${"%.1f".format(lv.meanR)},${"%.1f".format(lv.meanG)},${"%.1f".format(lv.meanB)}) " +
                        "patches(R=${"%.1f".format(lvR.luma)},G=${"%.1f".format(lvG.luma)},B=${"%.1f".format(lvB.luma)}) cp=$cp",
                )
                var outJm: ColorMetrics? = null
                var outJp: List<PatchRgb>? = null
                if (captureStill) {
                    val (jpg, wall) = fireStillAndWait(rt, workRoot, "FS_$name")
                    if (jpg != null) {
                        val (jm, jp) = analyzeJpeg(jpg)
                        outJm = jm
                        outJp = jp
                        val jB = jp[12]
                        val jG = jp[13]
                        val jR = jp[14]
                        // Also dump Still ISP bank snapshot highlights!
                        val snap = rt.owner.submit {
                            val isp = rt.host.components().single { it.descriptor.id == "soc-isp" }.component as StatefulComponent
                            isp.saveSnapshot()
                        }.join()
                        @Suppress("UNCHECKED_CAST")
                        val compMap = snap["companionEngines"] as? Map<String, Any?>
                        @Suppress("UNCHECKED_CAST")
                        val w87 = (compMap?.get("isp87000Words") as? List<Number>)?.map { it.toLong() }
                        @Suppress("UNCHECKED_CAST")
                        val w88 = (compMap?.get("isp88000Words") as? List<Number>)?.map { it.toLong() }
                        @Suppress("UNCHECKED_CAST")
                        val w98 = (compMap?.get("isp98000Words") as? List<Number>)?.map { it.toLong() }
                        val nz87 = w87?.withIndex()?.filter { it.value != 0L }?.take(12)?.joinToString(",") { "0x${(it.index * 4).toString(16)}=0x${it.value.toString(16)}" }
                        val nz88 = w88?.withIndex()?.filter { it.value != 0L }?.take(12)?.joinToString(",") { "0x${(it.index * 4).toString(16)}=0x${it.value.toString(16)}" }
                        val nz98 = w98?.withIndex()?.filter { it.value != 0L }?.take(12)?.joinToString(",") { "0x${(it.index * 4).toString(16)}=0x${it.value.toString(16)}" }
                        println(
                            "[AUDIT][FILMSIM][JPG][$name] ${jm.width}x${jm.height} luma=${"%.1f".format(jm.meanLuma)} std=${"%.1f".format(jm.stdLuma)} " +
                                "chroma=${"%.2f".format(jm.meanChroma)} sat=${"%.1f".format(jm.meanSat)} " +
                                "RGB=(${"%.1f".format(jm.meanR)},${"%.1f".format(jm.meanG)},${"%.1f".format(jm.meanB)}) " +
                                "patches(R=${"%.1f".format(jR.luma)},G=${"%.1f".format(jG.luma)},B=${"%.1f".format(jB.luma)}) " +
                                "wall=${"%.2f".format(wall)}s 87=[$nz87] 88=[$nz88] 98=[$nz98]",
                        )
                    }
                }
                return FilmSimSample(lv, lvPatches, outJm, outJp)
            }

            val sProvia = dumpFilmSim("PROVIA", captureStill = true)

            // First time opening menu: move down 3 from R0 IMAGE SIZE to R3 FILM SIMULATION
            assertTrue(ensureMenuOpen(rt))
            repeat(3) { tapButton(rt, "down", 80L, 200L) }
            // Enter FILM SIMULATION -> idx=1 VELVIA
            tapButton(rt, "menu", 85L, 320L)
            tapButton(rt, "down", 75L, 210L)
            currentIdx = 1
            tapButton(rt, "menu", 85L, 320L)
            returnToStillHud(rt)
            stepVirtualMs(rt, 600L)
            val sVelvia = dumpFilmSim("VELVIA", captureStill = true)

            selectFilmSim(3) // CLASSIC CHROME
            val sChrome = dumpFilmSim("CLASSIC_CHROME", captureStill = true)

            selectFilmSim(6) // CLASSIC Neg.
            val sClassicNeg = dumpFilmSim("CLASSIC_NEG", captureStill = false)

            selectFilmSim(8) // ETERNA
            val sEterna = dumpFilmSim("ETERNA", captureStill = false)

            selectFilmSim(9) // ETERNA BLEACH BYPASS
            val sBleach = dumpFilmSim("ETERNA_BLEACH_BYPASS", captureStill = true)

            selectFilmSim(12) // SEPIA
            val sSepia = dumpFilmSim("SEPIA", captureStill = true)

            // ACROS STD (idx=10, sub 0), then ACROS+R (sub 2), ACROS+G (sub 3)
            selectFilmSim(10, subIdx = 0)
            val sAcrosStd = dumpFilmSim("ACROS_STD", captureStill = false)

            // Re-open FILM SIMULATION (cursor at idx=10 ACROS -> menu -> cursor at sub 0 STD -> down x2 = R -> menu)
            assertTrue(ensureMenuOpen(rt))
            tapButton(rt, "menu", 85L, 320L)
            tapButton(rt, "menu", 85L, 300L)
            repeat(2) { tapButton(rt, "down", 75L, 210L) } // R filter
            tapButton(rt, "menu", 85L, 320L)
            returnToStillHud(rt)
            stepVirtualMs(rt, 600L)
            val sAcrosR = dumpFilmSim("ACROS_R", captureStill = true)

            // ACROS+G (cursor at sub 2 R -> down x1 = G)
            assertTrue(ensureMenuOpen(rt))
            tapButton(rt, "menu", 85L, 320L)
            tapButton(rt, "menu", 85L, 300L)
            tapButton(rt, "down", 75L, 210L) // G filter
            tapButton(rt, "menu", 85L, 320L)
            returnToStillHud(rt)
            stepVirtualMs(rt, 600L)
            val sAcrosG = dumpFilmSim("ACROS_G", captureStill = false)

            // Strict quantitative Film Simulation fidelity assertions across LiveView AND 102MP Still JPEG!
            assertTrue(sVelvia.lv.meanChroma > sProvia.lv.meanChroma + 10.0, "LV Velvia must be more saturated than Provia")
            assertTrue(sProvia.lv.meanChroma > sChrome.lv.meanChroma + 10.0, "LV Provia must exceed Classic Chrome chroma")
            assertTrue(sChrome.lv.meanChroma > sBleach.lv.meanChroma + 10.0, "LV Classic Chrome must exceed Bleach Bypass chroma")
            assertTrue(sEterna.lv.meanChroma < sProvia.lv.meanChroma - 15.0, "LV Eterna must be softer/less saturated than Provia")
            assertTrue(sClassicNeg.lv.meanChroma < sProvia.lv.meanChroma - 10.0, "LV Classic Neg must differ from Provia")
            assertTrue(sBleach.lv.meanChroma > 20.0, "LV Bleach Bypass must retain desaturated color")
            assertTrue(sSepia.lv.meanChroma > 25.0 && sSepia.lv.meanR > sSepia.lv.meanB + 25.0, "LV Sepia must have warm tint")
            assertTrue(sAcrosStd.lv.meanChroma < 1.5 && sAcrosR.lv.meanChroma < 1.5 && sAcrosG.lv.meanChroma < 1.5, "LV ACROS must be neutral grayscale")
            assertTrue(sAcrosR.lvPatches[14].luma > sAcrosStd.lvPatches[14].luma + 35.0, "LV ACROS+R must boost Red patch")
            assertTrue(sAcrosG.lvPatches[13].luma > sAcrosR.lvPatches[13].luma + 15.0, "LV ACROS+G must boost Green patch vs ACROS+R")

            val jProvia = requireNotNull(sProvia.jpg)
            val jVelvia = requireNotNull(sVelvia.jpg)
            val jChrome = requireNotNull(sChrome.jpg)
            val jBleach = requireNotNull(sBleach.jpg)
            val jSepia = requireNotNull(sSepia.jpg)
            val jAcrosR = requireNotNull(sAcrosR.jpg)
            val jpAcrosR = requireNotNull(sAcrosR.jpgPatches)
            assertTrue(jVelvia.meanChroma > jProvia.meanChroma + 10.0, "102MP JPEG Velvia (${jVelvia.meanChroma}) must exceed Provia (${jProvia.meanChroma})")
            assertTrue(jProvia.meanChroma > jChrome.meanChroma + 10.0, "102MP JPEG Provia (${jProvia.meanChroma}) must exceed Classic Chrome (${jChrome.meanChroma})")
            assertTrue(jChrome.meanChroma > jBleach.meanChroma + 10.0, "102MP JPEG Classic Chrome (${jChrome.meanChroma}) must exceed Bleach Bypass (${jBleach.meanChroma})")
            assertTrue(jBleach.meanChroma > 20.0, "102MP JPEG Bleach Bypass (${jBleach.meanChroma}) must stay color, NOT B&W")
            assertTrue(jSepia.meanChroma > 25.0 && jSepia.meanR > jSepia.meanB + 25.0, "102MP JPEG Sepia (${jSepia.meanChroma}) must retain authentic warm sepia tint")
            assertTrue(jAcrosR.meanChroma < 1.5, "102MP JPEG ACROS+R (${jAcrosR.meanChroma}) must be true neutral grayscale")
            assertTrue(jpAcrosR[14].luma > jpAcrosR[13].luma + 35.0, "102MP JPEG ACROS+R must boost Red patch (${jpAcrosR[14].luma}) vs Green (${jpAcrosR[13].luma})")

            // Switch to Movie Mode and verify Movie Film Simulation & uncapped LV speed!
            patchComp(rt, "buttons", mapOf("movieMode" to true))
            stepVirtualMs(rt, 2400L)
            val sMovDefault = dumpFilmSim("MOVIE_DEFAULT", captureStill = false)
            assertTrue(sMovDefault.lv.meanChroma > 40.0, "Movie default PROVIA must be color")
            profileUncappedWindow(rt, "MOVIE_LV_DEFAULT", virtualMs = 1200L)

            // Switch back to STILL and profile ACROS+G uncapped speed
            patchComp(rt, "buttons", mapOf("movieMode" to false))
            stepVirtualMs(rt, 2000L)
            profileUncappedWindow(rt, "STILL_LV_ACROS_G", virtualMs = 1500L)
        }
    }

    @Test
    fun auditOpticalFiltersFidelityAndUncappedPerf(@TempDir tempRoot: Path) {
        val workRoot = prepareWorkRoot(tempRoot, "audit-filters")
        val config = LinkedHashMap(Formats.read(workRoot.resolve("configs/emulator.yaml"))).apply {
            put("realTimePacer", false)
        }
        EmulatorRuntime(workRoot, config, telemetryDisabled = true).use { rt ->
            bootToStillLiveView(rt)
            stepVirtualMs(rt, 1200L)

            fun readAe(): Triple<Long, Int, String> = rt.owner.submit {
                val p = requireNotNull(rt.host.ports.find(Imx461ExposurePort.PORT_ID, Imx461ExposurePort::class.java))
                val eff = Imx461ExposurePort.computeEffectiveExposure(p)
                Triple(eff.durationNanos, eff.iso, "shr=${p.shr15} svr=${p.svr12} pgc=${p.pgc12} hcg=${p.hcgEnabled}")
            }.join()

            // 1. Baseline (No Filter) in P mode
            val baseAe = readAe()
            val baseLv = captureDisplayMetrics(rt)
            val basePerf = profileUncappedWindow(rt, "NO_FILTER_LV", virtualMs = 1500L)
            val (baseJpg, baseJpgWall) = fireStillAndWait(rt, workRoot, "NO_FILTER")
            val baseJm = baseJpg?.let { analyzeJpeg(it).first }
            println("[AUDIT][FILTER][NO_FILTER] AE=$baseAe LV=${"%.1f".format(baseLv.meanLuma)} JPG=${baseJm?.meanLuma} wall=${"%.2f".format(baseJpgWall)}s")

            // 2. ND8 (3 EV) in P mode -> authentic AE response!
            patchComp(rt, "optical-filter", mapOf("enabled" to true, "ndPreset" to "ND8"))
            stepVirtualMs(rt, 1800L)
            val nd8Ae = readAe()
            val nd8Lv = captureDisplayMetrics(rt)
            val nd8Perf = profileUncappedWindow(rt, "ND8_LV", virtualMs = 1500L)
            println("[AUDIT][FILTER][ND8_P_AE] AE=$nd8Ae (base=$baseAe) LV=${"%.1f".format(nd8Lv.meanLuma)}")

            // 3. ND64 (6 EV) in P mode -> stronger AE response!
            patchComp(rt, "optical-filter", mapOf("enabled" to true, "ndPreset" to "ND64"))
            stepVirtualMs(rt, 2000L)
            val nd64Ae = readAe()
            val nd64Lv = captureDisplayMetrics(rt)
            println("[AUDIT][FILTER][ND64_P_AE] AE=$nd64Ae LV=${"%.1f".format(nd64Lv.meanLuma)}")

            // 4. Manual Mode (M): ND OFF vs ND8 (3 EV) darkening in LV & 102MP JPEG
            patchComp(rt, "optical-filter", mapOf("ndPreset" to "OFF"))
            stepVirtualMs(rt, 1200L)
            patchComp(rt, "soc-adc", mapOf("modeDial" to "M"))
            stepVirtualMs(rt, 600L)
            val mOffLv = captureDisplayMetrics(rt)
            val (mOffJpg, _) = fireStillAndWait(rt, workRoot, "M_ND_OFF")
            val mOffJm = mOffJpg?.let { analyzeJpeg(it).first }

            patchComp(rt, "optical-filter", mapOf("enabled" to true, "ndPreset" to "ND8"))
            stepVirtualMs(rt, 600L)
            val mNd8Lv = captureDisplayMetrics(rt)
            val (mNd8Jpg, _) = fireStillAndWait(rt, workRoot, "M_ND8")
            val mNd8Jm = mNd8Jpg?.let { analyzeJpeg(it).first }
            println("[AUDIT][FILTER][M_MODE_ND8] OFF(LV=${"%.1f".format(mOffLv.meanLuma)},JPG=${mOffJm?.meanLuma}) -> ND8(LV=${"%.1f".format(mNd8Lv.meanLuma)},JPG=${mNd8Jm?.meanLuma})")

            // Back to P mode, clear ND
            patchComp(rt, "soc-adc", mapOf("modeDial" to "P"))
            patchComp(rt, "optical-filter", mapOf("ndPreset" to "OFF"))
            stepVirtualMs(rt, 800L)

            // 5. GND 3.0 EV (top vs bottom ratio in LV & JPEG!)
            patchComp(rt, "optical-filter", mapOf("enabled" to true, "gndEnabled" to true, "gndStops" to 3.0, "gndHorizon" to 0.50, "gndFeather" to 0.15, "gndAngleDeg" to 0.0))
            stepVirtualMs(rt, 900L)
            val gndTop = captureDisplayMetrics(rt, 0.25, 0.08, 0.75, 0.30)
            val gndBot = captureDisplayMetrics(rt, 0.25, 0.70, 0.75, 0.92)
            val gndPerf = profileUncappedWindow(rt, "GND_3EV_LV", virtualMs = 1500L)
            val (gndJpg, _) = fireStillAndWait(rt, workRoot, "GND_3EV")
            val gndJpgTop = gndJpg?.let { analyzeJpeg(it, 0.25, 0.08, 0.75, 0.30).first }
            val gndJpgBot = gndJpg?.let { analyzeJpeg(it, 0.25, 0.70, 0.75, 0.92).first }
            println("[AUDIT][FILTER][GND_3EV] LV(top=${"%.1f".format(gndTop.meanLuma)},bot=${"%.1f".format(gndBot.meanLuma)}) JPG(top=${gndJpgTop?.meanLuma},bot=${gndJpgBot?.meanLuma})")

            // 6. Black Mist 1/2 (halation + perf)
            patchComp(rt, "optical-filter", mapOf("gndEnabled" to false, "mistEnabled" to true, "mistPreset" to "1/2"))
            stepVirtualMs(rt, 600L)
            val mistLv = captureDisplayMetrics(rt)
            val mistPerf = profileUncappedWindow(rt, "BLACK_MIST_HALF_LV", virtualMs = 1500L)

            // 7. Star 6pt (diffraction + perf)
            patchComp(rt, "optical-filter", mapOf("mistEnabled" to false, "starEnabled" to true, "starPoints" to 6L, "starStrength" to 1.0))
            stepVirtualMs(rt, 600L)
            val starLv = captureDisplayMetrics(rt)
            val starPerf = profileUncappedWindow(rt, "STAR_6PT_LV", virtualMs = 1500L)

            // 8. UV CHEAP_POOR (veiling glare + tint + perf)
            patchComp(rt, "optical-filter", mapOf("starEnabled" to false, "uvPreset" to "CHEAP_POOR"))
            stepVirtualMs(rt, 600L)
            val uvLv = captureDisplayMetrics(rt)
            val uvPerf = profileUncappedWindow(rt, "UV_CHEAP_LV", virtualMs = 1500L)

            // 9. Bokeh Mask STAR_5 (entrance pupil + perf) — wait 2400ms after lens swap so mount reconnect finishes!
            patchComp(rt, "optical-filter", mapOf("uvPreset" to "OFF", "bokehMask" to "STAR_5"))
            patchComp(rt, "lens", mapOf("template" to "gf110", "aperture" to 2.0, "focusDistanceM" to 1.2))
            stepVirtualMs(rt, 2400L)
            val bokehPerf = profileUncappedWindow(rt, "BOKEH_STAR5_LV", virtualMs = 1500L)

            // 10. Full Heavy Stack: UV + ND8 + GND + Black Mist 1/2 + Star 6pt on LiveView, 102MP Capture, AND Movie!
            patchComp(rt, "lens", mapOf("template" to "gf45-100", "focalLengthMm" to 63.0, "aperture" to 4.0, "focusDistanceM" to 2.5))
            patchComp(
                rt,
                "optical-filter",
                mapOf(
                    "enabled" to true,
                    "bokehMask" to "OFF",
                    "uvPreset" to "CHEAP_POOR",
                    "ndPreset" to "ND8",
                    "gndEnabled" to true,
                    "gndStops" to 2.0,
                    "mistEnabled" to true,
                    "mistPreset" to "1/2",
                    "starEnabled" to true,
                    "starPoints" to 6L,
                ),
            )
            stepVirtualMs(rt, 2400L)
            val stackPerf = profileUncappedWindow(rt, "FULL_STACK_LV", virtualMs = 1500L)
            val (_, stackJpgWall) = fireStillAndWait(rt, workRoot, "FULL_STACK")

            // Master Bypass check!
            patchComp(rt, "optical-filter", mapOf("enabled" to false))
            stepVirtualMs(rt, 600L)
            val bypassPerf = profileUncappedWindow(rt, "BYPASSED_STACK_LV", virtualMs = 1200L)

            // Movie Recording Perf: No Filter vs Black Mist + ND8 + GND
            patchComp(rt, "buttons", mapOf("movieMode" to true))
            stepVirtualMs(rt, 2200L)
            patchComp(rt, "optical-filter", mapOf("enabled" to false))
            stepVirtualMs(rt, 500L)
            // Start Movie REC
            patchComp(rt, "buttons", mapOf("shutterHalf" to true)); stepVirtualMs(rt, 200L)
            patchComp(rt, "buttons", mapOf("shutterFull" to true)); stepVirtualMs(rt, 180L)
            patchComp(rt, "buttons", mapOf("shutterFull" to false, "shutterHalf" to false))
            stepVirtualMs(rt, 600L)
            val movNoFilterPerf = profileUncappedWindow(rt, "MOVIE_REC_NO_FILTER", virtualMs = 1500L)

            patchComp(rt, "optical-filter", mapOf("enabled" to true))
            stepVirtualMs(rt, 400L)
            val movStackPerf = profileUncappedWindow(rt, "MOVIE_REC_FULL_STACK", virtualMs = 1500L)

            // Stop Movie REC
            patchComp(rt, "buttons", mapOf("shutterHalf" to true)); stepVirtualMs(rt, 180L)
            patchComp(rt, "buttons", mapOf("shutterFull" to true)); stepVirtualMs(rt, 180L)
            patchComp(rt, "buttons", mapOf("shutterFull" to false, "shutterHalf" to false))
            stepVirtualMs(rt, 800L)

            println(
                "[AUDIT][PERF_SUMMARY] " +
                    "NO_FILTER=${"%.2f".format(basePerf.speedRatio)}x(${"%.1f".format(basePerf.lvFps)}fps) " +
                    "ND8=${"%.2f".format(nd8Perf.speedRatio)}x " +
                    "GND=${"%.2f".format(gndPerf.speedRatio)}x " +
                    "MIST=${"%.2f".format(mistPerf.speedRatio)}x " +
                    "STAR=${"%.2f".format(starPerf.speedRatio)}x " +
                    "UV=${"%.2f".format(uvPerf.speedRatio)}x " +
                    "BOKEH=${"%.2f".format(bokehPerf.speedRatio)}x(${"%.1f".format(bokehPerf.lvFps)}fps) " +
                    "STACK=${"%.2f".format(stackPerf.speedRatio)}x " +
                    "BYPASS=${"%.2f".format(bypassPerf.speedRatio)}x " +
                    "JPG_WALL(base=${"%.2f".format(baseJpgWall)}s vs stack=${"%.2f".format(stackJpgWall)}s) " +
                    "MOV_REC(noFilt=${"%.2f".format(movNoFilterPerf.speedRatio)}x vs stack=${"%.2f".format(movStackPerf.speedRatio)}x)",
            )
            // Strict optical filter fidelity assertions:
            assertTrue(nd8Ae.first > baseAe.first * 2 || nd8Ae.second > baseAe.second * 2, "ND8 in P mode must trigger authentic AE compensation: base=$baseAe nd8=$nd8Ae")
            assertTrue(nd64Ae.second > baseAe.second * 4 || nd64Ae.first > baseAe.first * 4, "ND64 in P mode must trigger strong AE compensation: base=$baseAe nd64=$nd64Ae")
            assertTrue(mNd8Lv.meanLuma < mOffLv.meanLuma * 0.55, "ND8 in M mode must darken LV: off=${mOffLv.meanLuma} nd8=${mNd8Lv.meanLuma}")
            assertTrue(mNd8Jm != null && mOffJm != null && mNd8Jm.meanLuma < mOffJm.meanLuma * 0.55, "ND8 in M mode must darken 102MP JPEG: off=${mOffJm?.meanLuma} nd8=${mNd8Jm?.meanLuma}")
            assertTrue(gndTop.meanLuma < gndBot.meanLuma * 0.50, "GND 3EV must darken top vs bottom in LV: top=${gndTop.meanLuma} bot=${gndBot.meanLuma}")
            assertTrue(gndJpgTop != null && gndJpgBot != null && gndJpgTop.meanLuma < gndJpgBot.meanLuma * 0.50, "GND 3EV must darken top vs bottom in 102MP JPEG")
            assertTrue(mistLv.nonBlack > 120_000 && starLv.nonBlack > 120_000 && uvLv.nonBlack > 120_000)
            assertTrue(bokehPerf.displayFrames >= 30, "BOKEH_STAR5 must pump live frames smoothly after lens settle (got ${bokehPerf.displayFrames})")
        }
    }

    @Test
    fun probeDynamicSceneFilterPerfAndStillIspBankDiffs(@TempDir tempRoot: Path) {
        val workRoot = prepareWorkRoot(tempRoot, "audit-dyn-perf-and-still-banks")
        val config = LinkedHashMap(Formats.read(workRoot.resolve("configs/emulator.yaml"))).apply {
            put("realTimePacer", false)
        }
        EmulatorRuntime(workRoot, config, telemetryDisabled = true).use { rt ->
            bootToStillLiveView(rt)
            stepVirtualMs(rt, 900L)

            // Part A: Dump ALL Still ISP companion bank diffs between PROVIA, VELVIA, CLASSIC_CHROME, BLEACH_BYPASS, SEPIA
            fun snapshotCompanionBanks(): Map<String, List<Long>> = rt.owner.submit {
                val isp = rt.host.components().single { it.descriptor.id == "soc-isp" }.component as StatefulComponent
                val snap = isp.saveSnapshot()
                @Suppress("UNCHECKED_CAST")
                val comp = snap["companionEngines"] as Map<String, Any?>
                val out = LinkedHashMap<String, List<Long>>()
                for (k in listOf("isp86000Words", "isp87000Words", "isp88000Words", "isp89000Words", "isp8a000Words", "isp98000Words")) {
                    @Suppress("UNCHECKED_CAST")
                    val list = (comp[k] as? List<Number>)?.map { it.toLong() } ?: emptyList()
                    out[k] = list
                }
                out
            }.join()

            fun diffBanks(label: String, base: Map<String, List<Long>>, cur: Map<String, List<Long>>) {
                val sb = StringBuilder("[STILL-BANK-DIFF][$label]")
                for ((k, curW) in cur) {
                    val baseW = base[k] ?: continue
                    val diffs = curW.indices.filter { it < baseW.size && curW[it] != baseW[it] }
                    if (diffs.isNotEmpty()) {
                        val sample = diffs.take(20).joinToString(",") { i ->
                            "0x${(i * 4).toString(16)}:0x${baseW[i].toString(16)}->0x${curW[i].toString(16)}"
                        }
                        sb.append(" $k(${diffs.size})=[$sample]")
                    }
                }
                println(sb.toString())
            }

            fireStillAndWait(rt, workRoot, "BANK_PROVIA")
            val proviaBanks = snapshotCompanionBanks()

            var curIdx = 0
            fun switchSimAndDiff(name: String, idx: Int) {
                assertTrue(ensureMenuOpen(rt))
                if (curIdx == 0) repeat(3) { tapButton(rt, "down", 80L, 200L) }
                tapButton(rt, "menu", 85L, 320L)
                val d = idx - curIdx
                if (d > 0) repeat(d) { tapButton(rt, "down", 75L, 210L) }
                else if (d < 0) repeat(-d) { tapButton(rt, "up", 75L, 210L) }
                curIdx = idx
                tapButton(rt, "menu", 85L, 320L)
                returnToStillHud(rt)
                stepVirtualMs(rt, 500L)
                fireStillAndWait(rt, workRoot, "BANK_$name")
                diffBanks(name, proviaBanks, snapshotCompanionBanks())
            }

            switchSimAndDiff("VELVIA", 1)
            switchSimAndDiff("CLASSIC_CHROME", 3)
            switchSimAndDiff("NOSTALGIC_NEG", 7)
            switchSimAndDiff("ETERNA_BLEACH_BYPASS", 9)
            switchSimAndDiff("SEPIA", 12)

            // Restore PROVIA
            assertTrue(ensureMenuOpen(rt))
            tapButton(rt, "menu", 85L, 320L)
            repeat(12) { tapButton(rt, "up", 75L, 210L) }
            tapButton(rt, "menu", 85L, 320L)
            returnToStillHud(rt)

            // Part B: Dynamic animated scene (milk-frog?motion=on) uncapped perf across optical filters!
            // In Manual mode with fixed exposure so AE never alters shutter readout cadence!
            patchComp(rt, "cmos", mapOf("sourceKind" to "optical-scene", "sourceFile" to "scene://milk-frog?motion=on", "loop" to true))
            patchComp(rt, "soc-adc", mapOf("modeDial" to "M"))
            stepVirtualMs(rt, 800L)

            val pBase = profileUncappedWindow(rt, "DYN_NO_FILTER", virtualMs = 1500L)

            patchComp(rt, "optical-filter", mapOf("enabled" to true, "ndPreset" to "ND4"))
            stepVirtualMs(rt, 300L)
            val pNd = profileUncappedWindow(rt, "DYN_ND4", virtualMs = 1500L)

            patchComp(rt, "optical-filter", mapOf("ndPreset" to "OFF", "gndEnabled" to true, "gndStops" to 3.0))
            stepVirtualMs(rt, 300L)
            val pGnd = profileUncappedWindow(rt, "DYN_GND_3EV", virtualMs = 1500L)

            patchComp(rt, "optical-filter", mapOf("gndEnabled" to false, "mistEnabled" to true, "mistPreset" to "1/2"))
            stepVirtualMs(rt, 300L)
            val pMist = profileUncappedWindow(rt, "DYN_BLACK_MIST_HALF", virtualMs = 1500L)

            patchComp(rt, "optical-filter", mapOf("mistEnabled" to false, "starEnabled" to true, "starPoints" to 6L))
            stepVirtualMs(rt, 300L)
            val pStar = profileUncappedWindow(rt, "DYN_STAR_6PT", virtualMs = 1500L)

            patchComp(rt, "optical-filter", mapOf("starEnabled" to false, "uvPreset" to "CHEAP_POOR"))
            stepVirtualMs(rt, 300L)
            val pUv = profileUncappedWindow(rt, "DYN_UV_CHEAP", virtualMs = 1500L)

            patchComp(
                rt,
                "optical-filter",
                mapOf(
                    "enabled" to true,
                    "uvPreset" to "CHEAP_POOR",
                    "ndPreset" to "ND4",
                    "gndEnabled" to true,
                    "gndStops" to 2.0,
                    "mistEnabled" to true,
                    "mistPreset" to "1/2",
                    "starEnabled" to true,
                    "starPoints" to 6L,
                ),
            )
            stepVirtualMs(rt, 300L)
            val pStack = profileUncappedWindow(rt, "DYN_FULL_STACK", virtualMs = 1500L)

            // Also check Bokeh Mask STAR_5 on dynamic scene with wide aperture (wait 2400ms after lens swap!)
            patchComp(rt, "optical-filter", mapOf("enabled" to true, "uvPreset" to "OFF", "ndPreset" to "OFF", "gndEnabled" to false, "mistEnabled" to false, "starEnabled" to false, "bokehMask" to "STAR_5"))
            patchComp(rt, "lens", mapOf("template" to "gf110", "aperture" to 2.0, "focusDistanceM" to 1.2))
            stepVirtualMs(rt, 2400L)
            val pBokeh = profileUncappedWindow(rt, "DYN_BOKEH_STAR5", virtualMs = 1500L)

            println(
                "[AUDIT][DYN_PERF_SUMMARY] " +
                    "BASE=${"%.2f".format(pBase.speedRatio)}x(${"%.1f".format(pBase.lvFps)}fps) " +
                    "ND4=${"%.2f".format(pNd.speedRatio)}x " +
                    "GND=${"%.2f".format(pGnd.speedRatio)}x " +
                    "MIST=${"%.2f".format(pMist.speedRatio)}x " +
                    "STAR=${"%.2f".format(pStar.speedRatio)}x " +
                    "UV=${"%.2f".format(pUv.speedRatio)}x " +
                    "STACK=${"%.2f".format(pStack.speedRatio)}x " +
                    "BOKEH=${"%.2f".format(pBokeh.speedRatio)}x(${"%.1f".format(pBokeh.lvFps)}fps)",
            )
            assertTrue(pBokeh.displayFrames >= 20, "Dynamic STAR_5 bokeh must pump frames smoothly (got ${pBokeh.displayFrames})")
        }
    }

    @Test
    fun auditPasmAspectRawFlogZebraIbis(@TempDir tempRoot: Path) {
        val workRoot = prepareWorkRoot(tempRoot, "audit-pasm-aspect-raw-flog")
        val config = LinkedHashMap(Formats.read(workRoot.resolve("configs/emulator.yaml"))).apply {
            put("realTimePacer", false)
        }
        EmulatorRuntime(workRoot, config, telemetryDisabled = true).use { rt ->
            bootToStillLiveView(rt)
            stepVirtualMs(rt, 900L)

            // 1. PASM mode dial sweep + EV Comp (+2 / -2 EV via fn1Button + rearDial)
            for (mode in listOf("P", "A", "S", "M", "P")) {
                patchComp(rt, "soc-adc", mapOf("modeDial" to mode))
                stepVirtualMs(rt, 450L)
                val m = captureDisplayMetrics(rt)
                println("[AUDIT][PASM][$mode] scr=0x${readU32(rt, 0x01CC6424L).toString(16)} luma=${"%.1f".format(m.meanLuma)} nb=${m.nonBlack}")
            }

            // EV Comp test in P mode: +6 detents (+2 EV) vs -6 detents (-2 EV)
            val ev0Lv = captureDisplayMetrics(rt)
            patchComp(rt, "soc-adc", mapOf("fn1Button" to true))
            stepVirtualMs(rt, 120L)
            patchComp(rt, "soc-adc", mapOf("rearDialDetents" to 6L))
            stepVirtualMs(rt, 240L)
            patchComp(rt, "soc-adc", mapOf("rearDialDetents" to 0L, "fn1Button" to false))
            stepVirtualMs(rt, 900L)
            val evPlusLv = captureDisplayMetrics(rt)
            val (evPlusJpg, _) = fireStillAndWait(rt, workRoot, "EV_PLUS2")
            val evPlusJm = evPlusJpg?.let { analyzeJpeg(it).first }

            patchComp(rt, "soc-adc", mapOf("fn1Button" to true))
            stepVirtualMs(rt, 120L)
            patchComp(rt, "soc-adc", mapOf("rearDialDetents" to -12L))
            stepVirtualMs(rt, 240L)
            patchComp(rt, "soc-adc", mapOf("rearDialDetents" to 0L, "fn1Button" to false))
            stepVirtualMs(rt, 900L)
            val evMinusLv = captureDisplayMetrics(rt)
            val (evMinusJpg, _) = fireStillAndWait(rt, workRoot, "EV_MINUS2")
            val evMinusJm = evMinusJpg?.let { analyzeJpeg(it).first }
            println("[AUDIT][EV_COMP] EV0=${"%.1f".format(ev0Lv.meanLuma)} EV+2(LV=${"%.1f".format(evPlusLv.meanLuma)},JPG=${evPlusJm?.meanLuma}) EV-2(LV=${"%.1f".format(evMinusLv.meanLuma)},JPG=${evMinusJm?.meanLuma})")
            assertTrue(evPlusLv.meanLuma > evMinusLv.meanLuma + 25.0, "EV +2 must brighten LiveView vs EV -2")
            assertTrue(evPlusJm != null && evMinusJm != null && evPlusJm.meanLuma > evMinusJm.meanLuma + 25.0, "EV +2 must brighten 102MP JPEG vs EV -2")

            // Restore EV 0
            patchComp(rt, "soc-adc", mapOf("fn1Button" to true))
            stepVirtualMs(rt, 120L)
            patchComp(rt, "soc-adc", mapOf("rearDialDetents" to 6L))
            stepVirtualMs(rt, 240L)
            patchComp(rt, "soc-adc", mapOf("rearDialDetents" to 0L, "fn1Button" to false))
            stepVirtualMs(rt, 600L)

            // 2. Aspect Ratios via I.Q. P1 R0 IMAGE SIZE: L 4:3 (default) -> L 3:2 -> L 16:9 -> L 1:1 -> L 65:24 (XPan)
            // In IMAGE SIZE submenu: column 0 = L (rows: 4:3, 3:2, 16:9, 1:1, 65:24, 5:4, 7:6)
            val expectedDims = mapOf(
                "3:2" to (11648 to 7768),
                "16:9" to (11648 to 6552),
                "1:1" to (8736 to 8736),
                "65:24" to (11648 to 4304),
            )
            val aspectSteps = listOf("3:2" to 1, "16:9" to 1, "1:1" to 1, "65:24" to 1)
            for ((arLabel, downSteps) in aspectSteps) {
                assertTrue(ensureMenuOpen(rt))
                tapButton(rt, "menu", 85L, 320L) // open IMAGE SIZE (R0)
                repeat(downSteps) { tapButton(rt, "down", 75L, 220L) }
                tapButton(rt, "menu", 85L, 320L)
                returnToStillHud(rt)
                stepVirtualMs(rt, 450L)
                val (arJpg, wall) = fireStillAndWait(rt, workRoot, "AR_$arLabel")
                val jm = requireNotNull(arJpg?.let { analyzeJpeg(it).first }) { "Missing JPEG for aspect $arLabel" }
                println("[AUDIT][ASPECT][$arLabel] dim=${jm.width}x${jm.height} ratio=${"%.3f".format(jm.width.toDouble() / jm.height)} luma=${jm.meanLuma} wall=${"%.2f".format(wall)}s")
                val exp = expectedDims.getValue(arLabel)
                assertEquals(exp.first, jm.width, "Aspect $arLabel width mismatch")
                assertEquals(exp.second, jm.height, "Aspect $arLabel height mismatch")
            }
            // Restore L 4:3
            assertTrue(ensureMenuOpen(rt))
            tapButton(rt, "menu", 85L, 320L)
            repeat(4) { tapButton(rt, "up", 75L, 220L) }
            tapButton(rt, "menu", 85L, 320L)
            returnToStillHud(rt)

            // 2B. FINE+RAW capture verification (I.Q. P1 R0 -> DOWN 1 = R1 IMAGE QUALITY -> DOWN x3 = FINE+RAW)
            assertTrue(ensureMenuOpen(rt))
            tapButton(rt, "down", 85L, 220L) // R1 IMAGE QUALITY
            tapButton(rt, "menu", 85L, 320L)
            repeat(3) { tapButton(rt, "down", 85L, 220L) } // NORMAL -> SUPER FINE+RAW -> FINE+RAW
            tapButton(rt, "menu", 85L, 320L)
            returnToStillHud(rt)
            stepVirtualMs(rt, 450L)
            val (rawJpg, rawWall) = fireStillAndWait(rt, workRoot, "FINE_PLUS_RAW")
            val dcimDir = workRoot.resolve("runtime/compoments/sdcard-reader/sd-card-slot-1/DCIM")
            val rafFiles = if (Files.isDirectory(dcimDir)) {
                Files.walk(dcimDir).use { s ->
                    s.filter { Files.isRegularFile(it) && it.fileName.toString().endsWith(".RAF", ignoreCase = true) }.toList()
                }
            } else emptyList()
            val raf = rafFiles.maxByOrNull { it.fileName.toString() }
            val rafSize = raf?.let { Files.size(it) } ?: 0L
            val rafMagic = raf?.let { path ->
                val hdr = ByteArray(16)
                Files.newInputStream(path).use { it.read(hdr) }
                String(hdr, Charsets.US_ASCII)
            } ?: ""
            println("[AUDIT][RAW_PLUS_JPEG] jpg=${rawJpg?.fileName} raf=${raf?.fileName} rafBytes=$rafSize magic='$rafMagic' wall=${"%.2f".format(rawWall)}s")
            assertTrue(rawJpg != null && raf != null && rafSize > 50_000_000L && rafMagic.startsWith("FUJIFILMCCD-RAW"), "FINE+RAW must write valid JPG + RAF (raf=$raf bytes=$rafSize magic='$rafMagic')")

            // 3. IBIS + Gyro Tilt check
            patchComp(rt, "mma8452q", mapOf("rollDeg" to 90.0))
            stepVirtualMs(rt, 800L)
            val orient90 = readU32(rt, 0x018799F0L)
            patchComp(rt, "mma8452q", mapOf("rollDeg" to 0.0))
            stepVirtualMs(rt, 800L)
            val orient0 = readU32(rt, 0x018799F0L)
            val ibisState = compState(rt, "soc-spi")["biscom"]
            println("[AUDIT][GYRO_IBIS] orient90=$orient90 orient0=$orient0 biscom=$ibisState")
            assertTrue(orient90 != orient0, "Gyro roll 90° vs 0° must update firmware orientation ($orient90 vs $orient0)")

            // 4. Movie Mode: Check Movie Menu Film Sim & F-Log!
            patchComp(rt, "buttons", mapOf("movieMode" to true))
            stepVirtualMs(rt, 2200L)
            val movLv = captureDisplayMetrics(rt)
            val movCp = compState(rt, "soc-isp")["colorPipeline"]
            println("[AUDIT][MOVIE_SPOT] scr=0x${readU32(rt, 0x01CC6424L).toString(16)} luma=${"%.1f".format(movLv.meanLuma)} chroma=${"%.2f".format(movLv.meanChroma)} cp=$movCp")
        }
    }
}
