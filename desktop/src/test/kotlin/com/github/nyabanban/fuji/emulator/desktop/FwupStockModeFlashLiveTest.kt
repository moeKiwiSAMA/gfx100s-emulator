package com.github.nyabanban.fuji.emulator.desktop

import com.github.nyabanban.fuji.emulator.api.DmaMemory
import com.github.nyabanban.fuji.emulator.runtime.Formats
import com.github.nyabanban.fuji.emulator.runtime.NorFlashTool
import com.github.nyabanban.fuji.emulator.runtime.RelaxedFlashPersistence
import org.junit.jupiter.api.Assumptions.assumeTrue
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.io.TempDir
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.StandardCopyOption
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertNotEquals
import kotlin.test.assertTrue

/**
 * End-to-end live Dynarmic verification of stock GFX100S 2.13 Firmware Update (`FWUP`) mode:
 *   `DISP/BACK` held + Power ON -> `0x0601` (`VERSION_INFO`) -> `0x060C` (`BODY`)
 *   -> `0x0604` (`CANCEL`) -> `UP` -> `0x0605` (`OK`) -> `0x0606` (`CONFIRM`)
 *   -> `0x0607` (`PROCESSING`) -> `0x0609` (`PGUP_COMP`),
 * flashing a synthetic patched `GXUP0004.DAT` (version `2.13` preserved, valid `seg0` checksum)
 * from SD Slot 1 (`A:\GXUP0004.DAT`) into unified 64 MiB `nor-flash.bin`, then cold-rebooting
 * from the newly flashed NOR image.
 */
class FwupStockModeFlashLiveTest {
    companion object {
        private const val DAT_HEADER_SIZE = 0x274
        private const val DAT_SEG0_CHECKSUM_OFFSET = 0x20C
        private const val DAT_SEG0_LENGTH_OFFSET = 0x248
        private const val PATCH_NOR_OFFSET = 0x0003B000 // Unused zero tail inside boot.bin (NOR 0x020000..0x03FFFF)
        private val SYNTHETIC_MARKER = byteArrayOf(
            0x46, 0x57, 0x55, 0x50, // "FWUP"
            0x54, 0x45, 0x53, 0x54, // "TEST"
            0x32, 0x2E, 0x31, 0x33, // "2.13"
            0x5A, 0xA5.toByte(), 0x12, 0x34,
        )
    }

    private fun copyReleaseTree(src: Path, dst: Path) {
        Files.walk(src).use { stream ->
            stream.forEach { path ->
                val rel = src.relativize(path)
                val target = dst.resolve(rel)
                if (Files.isDirectory(path)) {
                    Files.createDirectories(target)
                } else {
                    Files.createDirectories(target.parent)
                    val name = path.fileName.toString()
                    if (name.endsWith(".jar") || name.endsWith(".so") || name.endsWith(".so.2")) {
                        try {
                            Files.createLink(target, path)
                        } catch (_: Throwable) {
                            Files.copy(path, target, StandardCopyOption.REPLACE_EXISTING)
                        }
                    } else {
                        Files.copy(path, target, StandardCopyOption.REPLACE_EXISTING)
                    }
                }
            }
        }
    }

    private fun buildPatchedDat(stockDat: Path, outputDat: Path) {
        val dat = Files.readAllBytes(stockDat)
        val hdr = ByteBuffer.wrap(dat, 0, DAT_HEADER_SIZE).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(6, hdr.getInt(0), "Expected type-6 GXUP0004.DAT")
        val seg0Len = hdr.getInt(DAT_SEG0_LENGTH_OFFSET)
        assertTrue(seg0Len > PATCH_NOR_OFFSET + SYNTHETIC_MARKER.size)

        // Verify original bytes at PATCH_NOR_OFFSET decode to all zero before patching
        val fileOff = DAT_HEADER_SIZE + PATCH_NOR_OFFSET
        for (i in SYNTHETIC_MARKER.indices) {
            val plain = (dat[fileOff + i].toInt() xor 0xFF) and 0xFF
            assertEquals(0, plain, "Expected zero tail in stock boot.bin at +0x${(PATCH_NOR_OFFSET + i).toString(16)}")
            dat[fileOff + i] = (SYNTHETIC_MARKER[i].toInt() xor 0xFF).toByte()
        }

        // Recompute seg0 bitwise-NOT 1's-complement checksum (~sum(byte ^ 0xFF)) at header +0x20C
        var sum = 0L
        for (i in 0 until seg0Len) {
            sum = (sum + ((dat[DAT_HEADER_SIZE + i].toInt() xor 0xFF) and 0xFF)) and 0xFFFF_FFFFL
        }
        val newChecksum = sum.inv() and 0xFFFF_FFFFL
        ByteBuffer.wrap(dat, DAT_SEG0_CHECKSUM_OFFSET, 4).order(ByteOrder.LITTLE_ENDIAN).putInt(newChecksum.toInt())

        Files.createDirectories(outputDat.parent)
        Files.write(outputDat, dat)
    }

    private fun readU32(rt: EmulatorRuntime, addr: Long): Int =
        rt.owner.submit {
            val mem = requireNotNull(rt.host.ports.find("cpu.memory", DmaMemory::class.java))
            val buf = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN)
            mem.read(addr, buf)
            buf.getInt(0)
        }.join()

    private fun readU8(rt: EmulatorRuntime, addr: Long): Int =
        rt.owner.submit {
            val mem = requireNotNull(rt.host.ports.find("cpu.memory", DmaMemory::class.java))
            val buf = ByteBuffer.allocate(1)
            mem.read(addr, buf)
            buf.get(0).toInt() and 0xFF
        }.join()

    private fun stepBy(rt: EmulatorRuntime, deltaTicks: Long, maxCalls: Int = 50_000) {
        val target = rt.telemetry.virtualTick + deltaTicks
        var calls = 0
        while (rt.telemetry.virtualTick < target && calls < maxCalls) {
            val ok = rt.owner.submit {
                var cont = true
                var i = 0
                while (cont && i < 64 && rt.telemetry.virtualTick < target && !rt.session.isSocPoweredOff) {
                    cont = rt.session.stepFast()
                    i++
                }
                rt.displayBridge.publishAll(rt.host.ports)
                cont
            }.join()
            if (!ok || rt.session.isSocPoweredOff) break
            calls++
        }
    }

    private fun tap(rt: EmulatorRuntime, key: String, hold: Long = 5_000_000L, settle: Long = 35_000_000L) {
        rt.owner.submit { rt.host.patchLatestDirect("buttons", mapOf(key to true), persistToDisk = false) }.join()
        stepBy(rt, hold, maxCalls = 10_000)
        rt.owner.submit { rt.host.patchLatestDirect("buttons", mapOf(key to false), persistToDisk = false) }.join()
        stepBy(rt, settle, maxCalls = 10_000)
    }

    private fun dumpFwupDiagnostics(rt: EmulatorRuntime, label: String) {
        val scr = readU32(rt, 0x01CC6424L)
        val validFlag = readU8(rt, 0x01BE5910L)
        val newMaj = readU32(rt, 0x01BE5910L + 0x20CL)
        val newMin = readU32(rt, 0x01BE5910L + 0x210L)
        val curMaj = readU32(rt, 0x01BE5910L + 0x214L)
        val curMin = readU32(rt, 0x01BE5910L + 0x218L)
        val errCode = readU8(rt, 0x01BE5910L + 0x21CL)
        val sysErr = readU32(rt, 0x01BE0138L)
        val sess = rt.owner.submit { rt.session.state() }.join()
        val rf = sess["relaxedFallback"] as? Map<*, *>
        val flashImg = rt.owner.submit {
            rt.host.components().single { it.descriptor.id == "flash-image" }.component.state()
        }.join()
        val socFlash = rt.owner.submit {
            rt.host.components().single { it.descriptor.id == "soc-flash" }.component.state()
        }.join()
        val socSpi = rt.owner.submit {
            rt.host.components().single { it.descriptor.id == "soc-spi" }.component.state()
        }.join()
        val bisStatus = readU8(rt, 0x0338F315L)
        val bisTotal = readU8(rt, 0x0338F316L) or (readU8(rt, 0x0338F317L) shl 8)
        val bisNext = readU8(rt, 0x0338F318L) or (readU8(rt, 0x0338F319L) shl 8)
        val bisSmState = readU8(rt, 0x01A46164L)
        val bisTx0 = readU32(rt, 0x01868300L)
        val bisRx0 = readU32(rt, 0x01868B40L)
        val bisRetry = readU32(rt, 0x02A02354L)
        val bisErrFlag = readU32(rt, 0x02A0234CL)
        println(
            "[FWUP-DIAG][$label] tick=${rt.telemetry.virtualTick} scr=0x${scr.toString(16)} " +
                "valid=$validFlag new=$newMaj.${newMin.toString(16)} cur=$curMaj.${curMin.toString(16)} " +
                "fwupErr=$errCode sysErr=$sysErr status=${sess["status"]} " +
                "erases=${flashImg["eraseCount"]} progs=${flashImg["programCount"]} " +
                "bis={sm=$bisSmState st=$bisStatus tot=$bisTotal next=0x${bisNext.toString(16)} retry=$bisRetry errFlag=$bisErrFlag tx0=0x${bisTx0.toUInt().toString(16)} rx0=0x${bisRx0.toUInt().toString(16)} peer=${socSpi["biscomPeer"]}} " +
                "rf=$rf",
        )
    }

    private fun readNorSlice(norPath: Path, offset: Long, len: Int): ByteArray {
        val out = ByteArray(len)
        RandomAccessFile(norPath.toFile(), "r").use { raf ->
            raf.seek(offset)
            raf.readFully(out)
        }
        return out
    }

    @Test
    fun stockFwupModeFlashesPatchedFirmwareFromSd1AndRebootsCleanly(@TempDir tempRoot: Path) {
        val repo = Path.of(System.getProperty("componentProjectRoot"))
        val stagedRoot = repo.resolve("build/release-stage/linux-x86_64")
        val stockDat = repo.resolve("firmware-data/gfx100s/2.13/GXUP0004.DAT")
        assumeTrue(
            Files.isDirectory(stagedRoot) &&
                Files.isRegularFile(stagedRoot.resolve("configs/emulator.yaml")) &&
                Files.isRegularFile(stagedRoot.resolve("runtime/templates/factory-flash/nor-flash-2.13.bin")) &&
                Files.isRegularFile(stockDat),
            "Requires :stageReleaseLinux output and local stock GXUP0004.DAT",
        )

        val workRoot = tempRoot.resolve("fwup-flash-patched")
        copyReleaseTree(stagedRoot, workRoot)
        val liveNor = workRoot.resolve("flash/nor-flash.bin")
        val sd1Dir = workRoot.resolve("runtime/compoments/sdcard-reader/sd-card-slot-1")
        buildPatchedDat(stockDat, sd1Dir.resolve("GXUP0004.DAT"))

        val config = Formats.read(workRoot.resolve("configs/emulator.yaml")) + mapOf(
            "audio" to false,
            "httpPort" to 0,
            "telemetry" to mapOf("enabled" to false),
        )
        RelaxedFlashPersistence.prepare(workRoot, config)

        // Confirm NOR starts with all-zero stock bytes at PATCH_NOR_OFFSET
        val beforeBytes = readNorSlice(liveNor, PATCH_NOR_OFFSET.toLong(), SYNTHETIC_MARKER.size)
        assertContentEquals(ByteArray(SYNTHETIC_MARKER.size), beforeBytes)

        EmulatorRuntime(workRoot, config, telemetryDisabled = true).use { rt ->
            // Hold DISP/BACK before cold init -> enter FWUP mode 0x0601
            rt.owner.submit { rt.host.patchLatestDirect("buttons", mapOf("back" to true), persistToDisk = false) }.join()
            rt.owner.submit { rt.session.initialize() }.join()

            for (i in 0 until 40) {
                stepBy(rt, 15_000_000L, maxCalls = 10_000)
                if (readU32(rt, 0x01CC6424L) == 0x0601) break
            }
            stepBy(rt, 30_000_000L, maxCalls = 10_000)
            // Release DISP/BACK once inside VERSION_INFO (0x0601) so subsequent menu navigation works cleanly
            rt.owner.submit { rt.host.patchLatestDirect("buttons", mapOf("back" to false), persistToDisk = false) }.join()
            stepBy(rt, 15_000_000L, maxCalls = 10_000)
            dumpFwupDiagnostics(rt, "at-0601")
            assertEquals(0x0601, readU32(rt, 0x01CC6424L), "Expected FWUP VERSION_INFO 0x0601")

            // 0x0601 -> MENU/OK -> 0x060C (VERSION_INFO_OBJ_SEL, BODY)
            tap(rt, "menu")
            dumpFwupDiagnostics(rt, "after-menu-1")
            assertEquals(0x060C, readU32(rt, 0x01CC6424L), "Expected BODY selection 0x060C")

            // 0x060C -> MENU/OK -> 0x0604 (PGUP_YES_CANCEL_F, cursor=CANCEL)
            tap(rt, "menu")
            // Allow SD1 GXUP0004.DAT header probe to complete
            for (i in 0 until 15) {
                if (readU32(rt, 0x01CC6424L) == 0x0604) break
                stepBy(rt, 20_000_000L, maxCalls = 10_000)
            }
            dumpFwupDiagnostics(rt, "after-menu-2-body-probe")
            assertEquals(0x0604, readU32(rt, 0x01CC6424L), "Expected PGUP_YES_CANCEL_F 0x0604")

            // 0x0604 -> UP -> 0x0605 (cursor=OK)
            tap(rt, "up")
            dumpFwupDiagnostics(rt, "after-up-to-ok")
            assertEquals(0x0605, readU32(rt, 0x01CC6424L), "Expected PGUP_YES_CANCEL_F OK highlighted 0x0605")

            // 0x0605 -> MENU/OK -> 0x0606 (PGUP_CONFIRM_C)
            tap(rt, "menu")
            dumpFwupDiagnostics(rt, "after-menu-3-confirm")
            assertEquals(0x0606, readU32(rt, 0x01CC6424L), "Expected PGUP_CONFIRM_C 0x0606")

            // 0x0606 -> MENU/OK -> 0x0607 (PGUP_PROCESSING_C) -> 0x0609 (PGUP_COMP)
            tap(rt, "menu")
            dumpFwupDiagnostics(rt, "after-menu-4-start-flash")

            var lastScr = readU32(rt, 0x01CC6424L)
            for (i in 0 until 200) {
                stepBy(rt, 50_000_000L, maxCalls = 20_000)
                val scr = readU32(rt, 0x01CC6424L)
                if (scr != lastScr || i % 10 == 0) {
                    dumpFwupDiagnostics(rt, "flash-step-$i")
                    lastScr = scr
                }
                if (scr == 0x0608 || scr == 0x0609 || scr == 0x060A) break
            }
            dumpFwupDiagnostics(rt, "flash-final")
            val finalScr = readU32(rt, 0x01CC6424L)
            val fwupErr = readU8(rt, 0x01BE5910L + 0x21CL)
            val sessState = rt.owner.submit { rt.session.state() }.join()
            val rf = sessState["relaxedFallback"] as? Map<*, *>
            val mmioFallbacks = (rf?.get("mmioFallbacks") as? Number)?.toLong() ?: 0L
            val flashRefusals = (rf?.get("flashRefusals") as? Number)?.toLong() ?: 0L
            val flashState = rt.owner.submit {
                rt.host.components().single { it.descriptor.id == "flash-image" }.component.state()
            }.join()
            val eraseCount = (flashState["eraseCount"] as? Number)?.toLong() ?: 0L
            val programCount = (flashState["programCount"] as? Number)?.toLong() ?: 0L

            assertEquals(0x0609, finalScr, "Expected FWUP completion screen 0x0609 (PGUP_COMP), got 0x${finalScr.toString(16)}")
            assertEquals(0, fwupErr, "Expected fwupErr == 0 on completion")
            assertTrue(eraseCount > 16L, "Expected main NOR sector erases during FWUP, got $eraseCount")
            assertTrue(programCount > 128L, "Expected main NOR page programs during FWUP, got $programCount")
            assertEquals(0L, flashRefusals, "Expected 0 [RELAXED/FLASH] refusals during stock FWUP")
            assertEquals(0L, mmioFallbacks, "Expected 0 [RELAXED/MMIO] fallbacks during stock FWUP")
        }

        // Verify patched bytes persisted to flash/nor-flash.bin on disk
        val afterBytes = readNorSlice(liveNor, PATCH_NOR_OFFSET.toLong(), SYNTHETIC_MARKER.size)
        assertContentEquals(SYNTHETIC_MARKER, afterBytes, "Expected patched marker persisted in nor-flash.bin at 0x03B000")

        // Cold-reboot without DISP/BACK -> verify camera boots cleanly from newly flashed patched NOR
        EmulatorRuntime(workRoot, config, telemetryDisabled = true).use { rt2 ->
            rt2.owner.submit { rt2.session.initialize() }.join()
            var scr = 0
            for (i in 0 until 45) {
                stepBy(rt2, 20_000_000L, maxCalls = 10_000)
                scr = readU32(rt2, 0x01CC6424L)
                if (scr == 0x0421 || scr == 0x0100) break
            }
            assertTrue(scr == 0x0421 || scr == 0x0100, "Expected clean cold boot after FWUP flash, got 0x${scr.toString(16)}")
            val st2 = rt2.owner.submit { rt2.session.state() }.join()
            assertNotEquals("crashed", st2["status"])
        }
    }
}
