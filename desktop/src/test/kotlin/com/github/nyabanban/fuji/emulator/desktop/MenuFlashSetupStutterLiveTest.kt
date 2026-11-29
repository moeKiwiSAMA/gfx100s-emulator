package com.github.nyabanban.fuji.emulator.desktop

import com.github.nyabanban.fuji.emulator.api.DisplayPort
import com.github.nyabanban.fuji.emulator.api.DmaMemory
import com.github.nyabanban.fuji.emulator.runtime.Formats
import org.junit.jupiter.api.Assertions.assertTrue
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

/**
 * Live opt-in regression test (`FUJI_RUN_MENU_STUTTER_LIVE=1`) verifying that moving between
 * `FLASH SETTING` and `SET UP` in the unmodified stock GFX100S 2.13 Menu does not trigger a
 * false-positive full JIT cache wipe + mprotect storm when the firmware toggles L2 PTE cache
 * attributes on non-code DRAM/MMIO pages packed into a shared 4 KiB L2 page-table frame.
 */
class MenuFlashSetupStutterLiveTest {
    private data class TransitionMetrics(
        val label: String,
        val totalWallMs: Double,
        val totalVirtMs: Long,
        val firstChangeVms: Long,
        val firstChangeWallMs: Double,
        val cpuJitMaxUs: Double,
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

    private fun tapButton(rt: EmulatorRuntime, key: String, holdMs: Long = 95L, settleMs: Long = 450L) {
        patchComp(rt, "buttons", mapOf(key to true))
        stepVirtualMs(rt, holdMs)
        patchComp(rt, "buttons", mapOf(key to false))
        stepVirtualMs(rt, settleMs)
    }

    private fun captureMain(rt: EmulatorRuntime, outPng: Path?): IntArray = rt.owner.submit {
        val display = requireNotNull(rt.host.ports.find("display.main", DisplayPort::class.java))
        val w = display.width
        val h = display.height
        val px = IntArray(w * h)
        check(display.copyArgb(px)) { "No main LCD frame available" }
        if (outPng != null) {
            val img = BufferedImage(w, h, BufferedImage.TYPE_INT_RGB)
            img.setRGB(0, 0, w, h, px, 0, w)
            Files.createDirectories(outPng.parent)
            ImageIO.write(img, "png", outPng.toFile())
        }
        px
    }.join()

    private fun diffPixels(a: IntArray, b: IntArray): Int {
        var diffs = 0
        for (i in a.indices) if (a[i] != b[i]) diffs++
        return diffs
    }

    private fun profileTransition(
        rt: EmulatorRuntime,
        label: String,
        key: String,
        dumpDir: Path?,
    ): TransitionMetrics {
        val prevPx = captureMain(rt, dumpDir?.resolve("${label}_before.png"))
        val t0Wall = System.nanoTime()
        val t0Virt = rt.telemetry.virtualTick
        rt.profiler.start(intervalMs = 5L, sampleStacks = true)

        patchComp(rt, "buttons", mapOf(key to true))
        stepVirtualMs(rt, 95L)
        patchComp(rt, "buttons", mapOf(key to false))

        var firstChangeVms = -1L
        var firstChangeWallMs = -1.0
        var lastPx = prevPx
        for (step in 1..20) {
            stepVirtualMs(rt, 50L)
            val curPx = captureMain(rt, null)
            val dPrev = diffPixels(lastPx, curPx)
            if (dPrev > 500) {
                val vms = (rt.telemetry.virtualTick - t0Virt) / 54_000L
                if (firstChangeVms < 0) {
                    firstChangeVms = vms
                    firstChangeWallMs = (System.nanoTime() - t0Wall) / 1e6
                }
                lastPx = curPx
            }
        }
        val report = rt.profiler.stop()
        val totalWallMs = (System.nanoTime() - t0Wall) / 1e6
        val totalVms = (rt.telemetry.virtualTick - t0Virt) / 54_000L
        captureMain(rt, dumpDir?.resolve("${label}_after.png"))

        val pipe = report["pipelineBreakdown"] as? Map<*, *>
        val stages = (pipe?.get("stages") as? List<*>)?.mapNotNull { it as? Map<*, *> } ?: emptyList()
        val cpuJitMaxUs = stages.firstOrNull { (it["name"] ?: it["id"] ?: it["stage"]) == "CPU_JIT" }
            ?.get("maxMicros")
            ?.let { (it as? Number)?.toDouble() }
            ?: 0.0

        println(
            "[MENU-STUTTER] $label key=$key totalWall=${"%.1f".format(totalWallMs)}ms " +
                "totalVirt=${totalVms}ms firstChange=${firstChangeVms}vms/${"%.1f".format(firstChangeWallMs)}wms " +
                "cpuJitMaxUs=${"%.1f".format(cpuJitMaxUs)}",
        )
        return TransitionMetrics(
            label = label,
            totalWallMs = totalWallMs,
            totalVirtMs = totalVms,
            firstChangeVms = firstChangeVms,
            firstChangeWallMs = firstChangeWallMs,
            cpuJitMaxUs = cpuJitMaxUs,
        )
    }

    @Test
    fun menuFlashToSetupAndBackHasNoJitWipeStutter(@TempDir tempRoot: Path) {
        assumeTrue(System.getenv("FUJI_RUN_MENU_STUTTER_LIVE") == "1")
        val repo = Path.of(System.getProperty("componentProjectRoot"))
        val stagedRoot = System.getenv("FUJI_RELEASE_STAGE_DIR")
            ?.takeIf { it.isNotBlank() }
            ?.let(Path::of)
            ?: repo.resolve("build/release-stage/linux-x86_64")
        val workRoot = tempRoot.resolve("menu-stutter")
        copyDirectory(stagedRoot, workRoot)
        val dumpDir = System.getenv("FUJI_MENU_DUMP_DIR")
            ?.takeIf { it.isNotBlank() }
            ?.let(Path::of)

        val rawConfig = Formats.read(workRoot.resolve("configs/emulator.yaml"))
        val smpOverride = System.getenv("FUJI_SMP_THREADS")?.toBooleanStrictOrNull()
        val config = rawConfig + ("realTimePacer" to mapOf("enabled" to false)) +
            (if (smpOverride != null) mapOf("smpHostThreads" to smpOverride) else emptyMap())

        EmulatorRuntime(workRoot, config, telemetryDisabled = true).use { rt ->
            rt.owner.submit { rt.session.initialize() }.join()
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
            stepVirtualMs(rt, 800L)

            tapButton(rt, "menu", 95L, 600L)
            tapButton(rt, "left", 95L, 500L)
            tapButton(rt, "down", 95L, 450L) // I.Q. -> AF/MF
            tapButton(rt, "down", 95L, 450L) // AF/MF -> SHOOTING

            val shootToFlash = profileTransition(rt, "shoot_to_flash", "down", dumpDir)
            val flashToSetup = profileTransition(rt, "flash_to_setup", "down", dumpDir)
            val setupToFlash = profileTransition(rt, "setup_to_flash", "up", dumpDir)

            assertTrue(shootToFlash.firstChangeVms > 0L, "SHOOTING -> FLASH SETTING must update LCD")
            assertTrue(flashToSetup.firstChangeVms > 0L, "FLASH SETTING -> SET UP must update LCD")
            assertTrue(setupToFlash.firstChangeVms > 0L, "SET UP -> FLASH SETTING must update LCD")
            assertTrue(
                flashToSetup.totalWallMs < 1_100.0 && flashToSetup.cpuJitMaxUs < 60_000.0,
                "FLASH SETTING -> SET UP regressed into JIT wipe stutter: $flashToSetup",
            )
            assertTrue(
                setupToFlash.totalWallMs < 1_250.0 && setupToFlash.cpuJitMaxUs < 60_000.0,
                "SET UP -> FLASH SETTING regressed into JIT wipe stutter: $setupToFlash",
            )
        }
    }
}
