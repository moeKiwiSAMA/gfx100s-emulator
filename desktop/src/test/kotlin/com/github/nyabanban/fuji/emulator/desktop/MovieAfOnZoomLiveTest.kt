package com.github.nyabanban.fuji.emulator.desktop

import com.github.nyabanban.fuji.emulator.api.DisplayPort
import com.github.nyabanban.fuji.emulator.api.DmaMemory
import com.github.nyabanban.fuji.emulator.api.Imx461ExposurePort
import com.github.nyabanban.fuji.emulator.api.MmioDevice
import com.github.nyabanban.fuji.emulator.runtime.Formats
import org.junit.jupiter.api.Assumptions.assumeTrue
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.io.TempDir
import java.awt.image.BufferedImage
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.StandardCopyOption
import javax.imageio.ImageIO
import kotlin.math.abs
import kotlin.test.assertTrue

/**
 * Env-gated (`FUJI_RUN_MOVIE_AFON_LIVE=1`) live unmodified `GXUP0004.DAT` regression test verifying
 * that pressing `AF-ON` in Movie Preview (standby) does NOT spuriously zoom the image 1.333x when
 * firmware temporarily switches `LV1` from `1024x576` (`mdsel=0x92`) to full 4:3 `1024x768`
 * (`mdsel=0xB1`) at `slot_base = active_yAddr - 96 * stride` while `LCDC1` keeps cropping the
 * centered `1024x576` window (`0x174=0x00600000`, `0x178=0x02400400`).
 */
class MovieAfOnZoomLiveTest {
    private data class FrameMetrics(
        val qrSpanX: Int,
        val qrMinX: Int,
        val qrMaxX: Int,
        val lv1OutW: Int,
        val lv1OutH: Int,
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

    private fun stepVirtualMs(rt: EmulatorRuntime, deltaMs: Long) {
        stepVirtualTicks(rt, deltaMs * 54_000L)
    }

    private fun patchComp(rt: EmulatorRuntime, id: String, settings: Map<String, Any>) {
        rt.owner.submit { rt.host.patchLatestDirect(id, settings, persistToDisk = false) }.join()
    }

    private fun readU32(rt: EmulatorRuntime, addr: Long): Int = rt.owner.submit {
        val mem = requireNotNull(rt.host.ports.find("cpu.memory", DmaMemory::class.java))
        val buf = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN)
        mem.read(addr, buf)
        buf.getInt(0)
    }.join()

    private fun tapButton(rt: EmulatorRuntime, key: String, holdMs: Long = 95L, settleMs: Long = 400L) {
        patchComp(rt, "buttons", mapOf(key to true))
        stepVirtualMs(rt, holdMs)
        patchComp(rt, "buttons", mapOf(key to false))
        stepVirtualMs(rt, settleMs)
    }

    /**
     * Measures the horizontal span of the 3 static dark QR finder squares inside the right-side
     * target board (x in [550..820], y in [230..480]) using the neutral-gray contrast midpoint
     * `(minNeutralLuma + maxNeutralLuma) / 2` (requiring `>= 30` luma contrast so blown-out or
     * blank frames still fail with `span = 0`). At 1.0x framing this span is ~202 px (`595..796`);
     * a spurious 1.333x zoom jump expands it by ~+65 px immediately.
     */
    private fun measureQrBoardSpan(img: BufferedImage): Triple<Int, Int, Int> {
        var minLuma = 999
        var maxLuma = -1
        for (y in 230 until 480 step 2) {
            for (x in 550 until 820 step 2) {
                val p = img.getRGB(x, y)
                val r = (p ushr 16) and 0xFF
                val g = (p ushr 8) and 0xFF
                val b = p and 0xFF
                if (abs(r - g) < 20 && abs(g - b) < 20) {
                    val luma = (r * 77 + g * 150 + b * 29) ushr 8
                    if (luma < minLuma) minLuma = luma
                    if (luma > maxLuma) maxLuma = luma
                }
            }
        }
        val thresh = if (maxLuma - minLuma >= 30) (minLuma + maxLuma) / 2 else -1
        var minX = img.width
        var maxX = -1
        for (y in 230 until 480) {
            for (x in 550 until 820) {
                val p = img.getRGB(x, y)
                val r = (p ushr 16) and 0xFF
                val g = (p ushr 8) and 0xFF
                val b = p and 0xFF
                val luma = (r * 77 + g * 150 + b * 29) ushr 8
                val neutral = abs(r - g) < 20 && abs(g - b) < 20
                if (neutral && luma < thresh) {
                    if (x < minX) minX = x
                    if (x > maxX) maxX = x
                }
            }
        }
        val span = if (maxX >= minX) (maxX - minX + 1) else 0
        return Triple(span, minX, maxX)
    }

    private fun captureMetrics(rt: EmulatorRuntime, label: String, dumpDir: Path?): FrameMetrics = rt.owner.submit {
        val display = requireNotNull(rt.host.ports.find("display.main", DisplayPort::class.java))
        val w = display.width
        val h = display.height
        val px = IntArray(w * h)
        check(display.copyArgb(px)) { "No frame for $label" }
        val img = BufferedImage(w, h, BufferedImage.TYPE_INT_RGB)
        img.setRGB(0, 0, w, h, px, 0, w)
        if (dumpDir != null) {
            Files.createDirectories(dumpDir)
            ImageIO.write(img, "png", dumpDir.resolve("$label.png").toFile())
        }
        val (qrSpan, qrMinX, qrMaxX) = measureQrBoardSpan(img)
        val lv1 = requireNotNull(rt.host.ports.find("soc-isp.live-view-1", MmioDevice::class.java))
        val outSz = lv1.read(0x018L, 4)
        val outW = (outSz and 0xFFFFL).toInt() + 1
        val outH = ((outSz ushr 16) and 0xFFFFL).toInt() + 1
        val yAddr = lv1.read(0x0c4L, 4)
        val exp = rt.host.ports.find(Imx461ExposurePort.PORT_ID, Imx461ExposurePort::class.java)
        println(
            "[AFON-VERIFY] $label qrSpan=${qrSpan}px[$qrMinX..$qrMaxX] " +
                "LV1(addr=0x${yAddr.toString(16)} out=${outW}x${outH}) mdsel=0x${exp?.mdsel8?.toString(16)}",
        )
        FrameMetrics(qrSpan, qrMinX, qrMaxX, outW, outH)
    }.join()

    @Test
    fun moviePreviewAfOnDoesNotZoomDuringTemporary4x3AfSweep(@TempDir tempRoot: Path) {
        assumeTrue(System.getenv("FUJI_RUN_MOVIE_AFON_LIVE") == "1")
        val repo = Path.of(System.getProperty("componentProjectRoot"))
        val stagedRoot = System.getenv("FUJI_RELEASE_STAGE_DIR")
            ?.takeIf { it.isNotBlank() }
            ?.let(Path::of)
            ?: repo.resolve("build/release-stage/linux-x86_64")
        val workRoot = tempRoot.resolve("movie-afon")
        copyDirectory(stagedRoot, workRoot)
        val dumpDir = System.getenv("FUJI_AFON_DUMP_DIR")?.takeIf { it.isNotBlank() }?.let(Path::of)

        val rawConfig = Formats.read(workRoot.resolve("configs/emulator.yaml"))
        val config = rawConfig + ("realTimePacer" to mapOf("enabled" to false))

        EmulatorRuntime(workRoot, config, telemetryDisabled = true).use { rt ->
            rt.owner.submit { rt.session.initialize() }.join()
            // OOBE -> STILL
            for (i in 0 until 80) {
                stepVirtualMs(rt, 200L)
                if (readU32(rt, 0x01CC6424L) == 0x0421) break
            }
            stepVirtualMs(rt, 400L)
            for (attempt in 0 until 3) {
                if (readU32(rt, 0x01CC6424L) != 0x0421) break
                tapButton(rt, "menu", 95L, 550L)
            }
            tapButton(rt, "down", 95L, 350L)
            tapButton(rt, "down", 95L, 350L)
            tapButton(rt, "menu", 95L, 550L)
            tapButton(rt, "up", 85L, 250L)
            tapButton(rt, "menu", 95L, 550L)
            tapButton(rt, "menu", 95L, 550L)
            for (i in 0 until 40) {
                stepVirtualMs(rt, 250L)
                if (readU32(rt, 0x01CC6424L) == 0x0100) break
            }
            stepVirtualMs(rt, 600L)

            // Switch to MOVIE preview (standby) — default AF-S
            patchComp(rt, "buttons", mapOf("movieMode" to true))
            stepVirtualMs(rt, 4_000L)
            val before = captureMetrics(rt, "01-movie-before", dumpDir)
            assertTrue(before.qrSpanX in 160..240, "Expected QR finder span in 160..240px before AF-ON, got $before")

            // Press & hold AF-ON and sample through the entire temporary 4:3 mdsel=0xB1 AF sweep window
            patchComp(rt, "buttons", mapOf("afOn" to true))
            var saw4x3AfSweep = false
            for (ms in listOf(80L, 160L, 240L, 320L, 480L)) {
                stepVirtualMs(rt, 80L)
                val m = captureMetrics(rt, "02-movie-afon-${ms}ms", dumpDir)
                if (m.lv1OutW == 1024 && m.lv1OutH == 768) saw4x3AfSweep = true
                assertTrue(
                    abs(m.qrSpanX - before.qrSpanX) <= 18,
                    "Movie Preview AF-ON at ${ms}ms must NOT spuriously zoom (before=$before, now=$m)",
                )
            }
            assertTrue(saw4x3AfSweep, "Test must exercise stock 2.13's temporary 1024x768 4:3 Movie AF-S sweep")

            // Release AF-ON and confirm stable framing afterwards
            patchComp(rt, "buttons", mapOf("afOn" to false))
            stepVirtualMs(rt, 600L)
            val after = captureMetrics(rt, "03-movie-after", dumpDir)
            assertTrue(
                abs(after.qrSpanX - before.qrSpanX) <= 18,
                "Movie Preview after AF-ON release must match pre-AF-ON FoV (before=$before, after=$after)",
            )
        }
    }
}
