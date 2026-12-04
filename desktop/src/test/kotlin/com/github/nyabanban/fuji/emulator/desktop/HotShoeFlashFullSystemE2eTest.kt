package com.github.nyabanban.fuji.emulator.desktop

import com.github.nyabanban.fuji.emulator.api.DmaMemory
import com.github.nyabanban.fuji.emulator.api.Exposure
import com.github.nyabanban.fuji.emulator.api.FlashBurstKind
import com.github.nyabanban.fuji.emulator.api.FlashControlPort
import com.github.nyabanban.fuji.emulator.api.FlashMode
import com.github.nyabanban.fuji.emulator.api.FlashProfile
import com.github.nyabanban.fuji.emulator.api.FlashProtocolMode
import com.github.nyabanban.fuji.emulator.api.FlashSyncMode
import com.github.nyabanban.fuji.emulator.api.LensPort
import com.github.nyabanban.fuji.emulator.api.MmioDevice
import com.github.nyabanban.fuji.emulator.api.SensorPort
import com.github.nyabanban.fuji.emulator.api.ShutterMode
import com.github.nyabanban.fuji.emulator.api.ShutterPort
import com.github.nyabanban.fuji.emulator.api.ScheduledMmioDevice
import com.github.nyabanban.fuji.emulator.runtime.ComponentHost
import com.github.nyabanban.fuji.emulator.runtime.Formats
import com.github.nyabanban.fuji.emulator.runtime.NorFlashTool
import com.github.nyabanban.fuji.emulator.runtime.OwnerLoop
import org.junit.jupiter.api.Assumptions.assumeTrue
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.io.TempDir
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.StandardCopyOption
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertTrue

class HotShoeFlashFullSystemE2eTest {
    private val project = Path.of(System.getProperty("componentProjectRoot"))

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

    private fun encodeUartFrame(cmd: Int, payload: IntArray = intArrayOf()): ByteArray {
        val len = payload.size
        var sum = len + cmd
        for (p in payload) sum += p
        val out = ByteArray(4 + len)
        out[0] = 0x55.toByte()
        out[1] = (len and 0xFF).toByte()
        out[2] = (cmd and 0xFF).toByte()
        for (i in 0 until len) out[3 + i] = (payload[i] and 0xFF).toByte()
        out[3 + len] = ((-sum) and 0xFF).toByte()
        return out
    }

    private fun spiExchangeFrame(
        host: ComponentHost,
        gpioBanks: MmioDevice,
        spi3: MmioDevice,
        txBytes: IntArray,
    ): IntArray {
        // Assert GPIO(12,4) LOW (SPI3 CS active-low)
        gpioBanks.write((12L shl 6) + 0x00L, 4, (1L shl (16 + 4)))
        val rxOut = IntArray(txBytes.size)
        for (i in txBytes.indices) {
            spi3.write(0x08L, 4, (txBytes[i] and 0xFF).toLong())
            host.advanceTick(host.tick + 128L)
            rxOut[i] = (spi3.read(0x08L, 4) and 0xFFL).toInt()
        }
        // Deassert GPIO(12,4) HIGH (idle)
        gpioBanks.write((12L shl 6) + 0x00L, 4, (1L shl (16 + 4)) or (1L shl 4))
        return rxOut
    }

    private fun exposeStillShorts(sensor: SensorPort, exposure: Exposure): IntArray {
        val buf = ByteBuffer.allocate(1024 * 576 * 2).order(ByteOrder.LITTLE_ENDIAN)
        val written = sensor.exposeStill(exposure, buf)
        assertEquals(1024 * 576 * 2, written)
        buf.flip()
        val out = IntArray(1024 * 576)
        for (i in out.indices) out[i] = buf.short.toInt() and 0xFFFF
        return out
    }

    private fun regionMean(samples: IntArray, x0: Int, y0: Int, x1: Int, y1: Int, w: Int = 1024): Double {
        var sum = 0.0
        var count = 0
        for (y in y0 until y1) {
            val row = y * w
            for (x in x0 until x1) {
                sum += samples[row + x]
                count++
            }
        }
        return if (count > 0) sum / count else 0.0
    }

    private fun triggerMechanicalShutterAndExposeStill(
        host: ComponentHost,
        gpioBanks: MmioDevice,
        gpioScheduled: ScheduledMmioDevice,
        shutter: ShutterPort,
        cmos: SensorPort,
        lens: LensPort,
        exposureDurationNanos: Long,
    ): IntArray {
        // Stroke 1: Motor 2 H-bridge GPIO(7,7)=1, GPIO(7,8)=0 -> FRONT_CURTAIN_START + 6 optical gate edges -> FRONT_CURTAIN_OPEN
        gpioBanks.write((7L shl 6) + 0x00L, 4, (1L shl (16 + 7)) or (1L shl (16 + 8)) or (1L shl 7))
        for (step in 0 until 8) {
            host.advanceTick(host.tick + 85_000L)
            gpioScheduled.beforeInstruction(host.tick)
        }
        // Stop Motor 2
        gpioBanks.write((7L shl 6) + 0x00L, 4, (1L shl (16 + 7)) or (1L shl (16 + 8)))

        // Delayed CMOS still readout (after FRONT_CURTAIN_OPEN)
        val readoutTick = host.tick + 250_000L
        host.advanceTick(readoutTick)
        val samples = exposeStillShorts(
            cmos,
            Exposure(readoutTick, exposureDurationNanos, 100, lens.parameters()),
        )

        // Stroke 2 + TG_ACT to complete mechanical shutter cycle cleanly for the next shot
        gpioBanks.write((7L shl 6) + 0x00L, 4, (1L shl (16 + 7)) or (1L shl (16 + 8)) or (1L shl 8))
        for (step in 0 until 8) {
            host.advanceTick(host.tick + 85_000L)
            gpioScheduled.beforeInstruction(host.tick)
        }
        gpioBanks.write((7L shl 6) + 0x00L, 4, (1L shl (16 + 7)) or (1L shl (16 + 8)))
        shutter.onTgActRising(host.tick)
        val completeTick = host.tick + 130_000L * 54L
        host.advanceTick(completeTick)
        gpioScheduled.beforeInstruction(completeTick)
        return samples
    }

    @Test
    fun firmwareFreeFullStackUart0Spi3GpioShutterAndCmosIlluminationEndToEnd() {
        val home = IntegrationTest().fixture()
        try {
            val compRoot = home.resolve("compoments")
            copyDirectory(project.resolve("tools/release/component-configs"), compRoot)
            Files.createDirectories(compRoot.resolve("sdcard-reader/sd-card-slot-1"))
            Files.createDirectories(compRoot.resolve("sdcard-reader/sd-card-slot-2"))
            // Keep ShutterPort enabled, SPI3/UART0 active, hotshoe EF_X500 mounted, qr-ball steady scene
            Formats.atomicYaml(
                compRoot.resolve("soc-uart/soc-uart.yaml"),
                mapOf("profile" to "pl011-multi-uart-experimental-v1", "initialFill" to 0, "uart0IrqEnabled" to false, "uart1IrqEnabled" to false),
            )
            Formats.atomicYaml(
                compRoot.resolve("shutter/shutter.yaml"),
                mapOf("enabled" to true),
            )
            Formats.atomicYaml(
                compRoot.resolve("hotshoe-flash/hotshoe-flash.yaml"),
                mapOf(
                    "profile" to FlashProfile.EF_X500_TTL_HSS.name,
                    "mode" to FlashMode.TTL.name,
                    "syncMode" to FlashSyncMode.FRONT_CURTAIN.name,
                    "manualPowerRatio" to 1.0,
                    "zoomMm" to 50,
                    "autoFollowLensZoom" to false,
                    "headPitchDeg" to 0.0,
                    "initialChargeFraction" to 1.0,
                ),
            )
            Formats.atomicYaml(
                compRoot.resolve("cmos/cmos.yaml"),
                mapOf("sourceKind" to "optical-scene", "sourceFile" to "scene://qr-ball?motion=off", "loop" to true),
            )
            Formats.atomicYaml(
                compRoot.resolve("lens/lens.yaml"),
                mapOf("template" to "gf45-100", "opticsEnabled" to true, "blackLevel" to 256),
            )

            IntegrationTest().host(home) { owner, host ->
                owner.submit {
                    val gpioBanks = assertNotNull(host.ports.find("soc-gpio", MmioDevice::class.java))
                    val gpioComp = gpioBanks as ScheduledMmioDevice
                    val uart0 = assertNotNull(host.ports.find("soc-uart.uart0", MmioDevice::class.java))
                    val spi3 = assertNotNull(host.ports.find("soc-spi.spi3", MmioDevice::class.java))
                    val shutter = assertNotNull(host.ports.find(ShutterPort.PORT_NAME, ShutterPort::class.java))
                    val cmos = assertNotNull(host.ports.find("cmos", SensorPort::class.java))
                    val lens = assertNotNull(host.ports.find("lens", LensPort::class.java))
                    val flashCtrl = assertNotNull(host.ports.find(FlashControlPort.PORT_NAME, FlashControlPort::class.java))

                    // Power-peer must also be loaded and coexisting on UART0
                    assertTrue(host.components().any { it.descriptor.id == "power-peer" })

                    // 1. GPIO attach & ready lines (GPIO(12,4)=1, GPIO(11,10)=1)
                    val bank12In = gpioBanks.read((12L shl 6) + 0x14L, 4)
                    val bank11In = gpioBanks.read((11L shl 6) + 0x14L, 4)
                    assertTrue((bank12In and (1L shl 4)) != 0L, "GPIO(12,4) shoe-attach must read HIGH")
                    assertTrue((bank11In and (1L shl 10)) != 0L, "GPIO(11,10) ready must read HIGH")

                    // 2. UART0 MMIO 55 00 10 & 55 00 20 polling with real soc-uart + power-peer coexistence
                    fun uartExchange(cmd: Int): List<Int> {
                        for (b in encodeUartFrame(cmd)) {
                            uart0.write(0x00L, 4, (b.toInt() and 0xFF).toLong())
                        }
                        val rx = mutableListOf<Int>()
                        while ((uart0.read(0x18L, 4) and 0x10L) == 0L) {
                            rx += (uart0.read(0x00L, 4) and 0xFFL).toInt()
                        }
                        return rx
                    }
                    val u10 = uartExchange(0x10)
                    assertEquals(listOf(0x55, 0x01, 0x10, 0x01, 0xEE), u10)
                    val u20 = uartExchange(0x20)
                    assertEquals(0x80, u20[3])
                    assertEquals(2L, flashCtrl.telemetry().uartFramesReceived)

                    // 3. SPI3 MMIO full Mode 2 handshake: 0x23 -> 0x70..0x7C -> 0x36 -> 0x3A -> 0x50
                    spi3.write(0x00L, 4, 7L) // 8-bit
                    spi3.write(0x10L, 4, 2L) // divider=2
                    spi3.write(0x04L, 4, 2L) // enable
                    gpioBanks.write((12L shl 6) + 0x00L, 4, (1L shl (16 + 4)) or (1L shl 4)) // CS idle HIGH

                    val rx23 = spiExchangeFrame(host, gpioBanks, spi3, intArrayOf(0x23, 0xAA))
                    assertEquals(0x40, rx23[1] and 0xE0, "SPI3 0x23 must detect Mode 2 flash")
                    assertEquals(FlashProtocolMode.MODERN_MODE2, flashCtrl.telemetry().protocolMode)

                    val rx70 = spiExchangeFrame(host, gpioBanks, spi3, IntArray(13) { if (it == 0) 0x70 else 0xAA })
                    assertEquals(0x50, rx70[1])
                    for ((cmd, len) in listOf(0x74 to 30, 0x75 to 5, 0x78 to 84, 0x77 to 16, 0x7C to 51)) {
                        spiExchangeFrame(host, gpioBanks, spi3, IntArray(1 + len) { if (it == 0) cmd else 0xAA })
                    }

                    // 0x36 [0x17, 0x00] init + 0x3A 29B update (set MANUAL mode)
                    spiExchangeFrame(host, gpioBanks, spi3, intArrayOf(0x36, 0x17, 0x00))
                    val payload3A = IntArray(30) { if (it == 0) 0x3A else 0x00 }
                    payload3A[1] = 0x02 // MANUAL
                    spiExchangeFrame(host, gpioBanks, spi3, payload3A)
                    assertEquals(FlashMode.MANUAL, flashCtrl.telemetry().mode)

                    // 0x50 Pre-flash command over SPI3
                    host.advanceTick(host.tick + 100_000L)
                    spiExchangeFrame(host, gpioBanks, spi3, intArrayOf(0x50, 0x05, 0x00, 0x00, 0x00, 0x00, 0x40))
                    assertEquals(1L, flashCtrl.telemetry().preFlashesFired)
                    assertEquals(FlashBurstKind.PRE_FLASH, flashCtrl.telemetry().lastEmission?.kind)

                    // 4. Ambient dark baseline at 1/125s (durationNanos=2000 -> 8000 us) with flash OFF
                    host.patchLatestDirect("hotshoe-flash", mapOf("mode" to FlashMode.OFF.name), persistToDisk = false)
                    val ambient125 = triggerMechanicalShutterAndExposeStill(
                        host, gpioBanks, gpioComp, shutter, cmos, lens, exposureDurationNanos = 2_000L,
                    )
                    assertEquals(ShutterMode.MECHANICAL, shutter.telemetry().mode)
                    val ambCenter = regionMean(ambient125, 220, 180, 420, 380)

                    // 5. Real Shutter X-sync + MANUAL 1/1 flash genuinely brightens CMOS still image!
                    host.patchLatestDirect(
                        "hotshoe-flash",
                        mapOf("mode" to FlashMode.MANUAL.name, "manualPowerRatio" to 1.0, "syncMode" to FlashSyncMode.FRONT_CURTAIN.name),
                        persistToDisk = false,
                    )
                    flashCtrl.forceRechargeFull()
                    val lit125 = triggerMechanicalShutterAndExposeStill(
                        host, gpioBanks, gpioComp, shutter, cmos, lens, exposureDurationNanos = 2_000L,
                    )
                    assertTrue(flashCtrl.telemetry().mainFlashesFired >= 1L)
                    val litCenter = regionMean(lit125, 220, 180, 420, 380)
                    assertTrue(
                        litCenter > ambCenter + 2_500.0,
                        "Hot-shoe flash via Shutter X-sync must visibly brighten CMOS still image (lit=$litCenter vs amb=$ambCenter)",
                    )

                    // 6. mainMisfireRate=1.0 produces dark frame matching ambient baseline
                    host.patchLatestDirect("hotshoe-flash", mapOf("mainMisfireRate" to 1.0), persistToDisk = false)
                    flashCtrl.forceRechargeFull()
                    val misfire125 = triggerMechanicalShutterAndExposeStill(
                        host, gpioBanks, gpioComp, shutter, cmos, lens, exposureDurationNanos = 2_000L,
                    )
                    assertTrue(flashCtrl.telemetry().misfires >= 1L)
                    assertEquals(
                        ambCenter,
                        regionMean(misfire125, 220, 180, 420, 380),
                        1.0,
                        "mainMisfireRate=1.0 must produce unlit dark frame equal to ambient baseline",
                    )

                    // 7. syncOffsetUs=-3600us produces mechanical curtain shadow band (top lit, bottom dark!)
                    host.patchLatestDirect(
                        "hotshoe-flash",
                        mapOf("mainMisfireRate" to 0.0, "syncOffsetUs" to -3_600.0),
                        persistToDisk = false,
                    )
                    flashCtrl.forceRechargeFull()
                    val banded = triggerMechanicalShutterAndExposeStill(
                        host, gpioBanks, gpioComp, shutter, cmos, lens, exposureDurationNanos = 2_000L,
                    )
                    val bandTopDelta = regionMean(banded, 760, 40, 980, 180) - regionMean(ambient125, 760, 40, 980, 180)
                    val bandBotDelta = regionMean(banded, 760, 440, 980, 560) - regionMean(ambient125, 760, 440, 980, 560)
                    assertTrue(bandTopDelta > 200.0, "Early sync offset must illuminate top band (topDelta=$bandTopDelta)")
                    assertTrue(bandBotDelta < 5.0, "Bottom occluded band must remain dark on -3600us sync offset (botDelta=$bandBotDelta)")

                    // 8. HSS_FP removes curtain shadow band uniformly even at 1/1000s (durationNanos=250)!
                    host.patchLatestDirect("hotshoe-flash", mapOf("mode" to FlashMode.OFF.name, "syncOffsetUs" to 0.0), persistToDisk = false)
                    val amb1000 = triggerMechanicalShutterAndExposeStill(
                        host, gpioBanks, gpioComp, shutter, cmos, lens, exposureDurationNanos = 250L,
                    )
                    host.patchLatestDirect(
                        "hotshoe-flash",
                        mapOf("mode" to FlashMode.MANUAL.name, "syncMode" to FlashSyncMode.HSS_FP.name, "manualPowerRatio" to 1.0),
                        persistToDisk = false,
                    )
                    flashCtrl.forceRechargeFull()
                    val hss1000 = triggerMechanicalShutterAndExposeStill(
                        host, gpioBanks, gpioComp, shutter, cmos, lens, exposureDurationNanos = 250L,
                    )
                    assertEquals(FlashBurstKind.HSS_FP_TRAIN, flashCtrl.telemetry().lastEmission?.kind)
                    val hssCenterDelta = regionMean(hss1000, 220, 180, 420, 380) - regionMean(amb1000, 220, 180, 420, 380)
                    val hssTopDelta = regionMean(hss1000, 760, 40, 980, 180) - regionMean(amb1000, 760, 40, 980, 180)
                    val hssBotDelta = regionMean(hss1000, 760, 440, 980, 560) - regionMean(amb1000, 760, 440, 980, 560)
                    assertTrue(hssCenterDelta > 50.0, "HSS_FP must brighten subject strongly ($hssCenterDelta)")
                    assertTrue(hssTopDelta > 1.0 && hssBotDelta > 1.0, "HSS_FP must brighten top ($hssTopDelta) and bottom ($hssBotDelta)")
                    val hssRatio = hssTopDelta / hssBotDelta
                    assertTrue(hssRatio in 0.85..1.15, "HSS_FP must remove mechanical curtain shadow band uniformly (ratio=$hssRatio)")
                }.join()
            }
        } finally {
            home.toFile().deleteRecursively()
        }
    }

    @Test
    fun stockFw213BootsWithEfX500AttachedAndExecutesUart0AndSpi3GpioAttachCleanly(@TempDir tempRoot: Path) {
        val fwDir = project.resolve("firmware-data/gfx100s/2.13")
        val firmwareDat = fwDir.resolve("GXUP0004.DAT")
        val dynLib = CpuEngineConfig.findDynarmicLibrary(project, emptyMap())
        val releaseMeta = project.resolve("build/release-metadata/gfx100s-213-release.yaml")
        val factoryNor = project.resolve("build/release-factory-flash/nor-flash-2.13.bin")
        assumeTrue(
            Files.isDirectory(fwDir) &&
                Files.isRegularFile(firmwareDat) &&
                dynLib != null,
            "Requires local firmware-data/gfx100s/2.13/GXUP0004.DAT and libfuji_dynarmic",
        )

        val compFixture = IntegrationTest().fixture()
        val workRoot = tempRoot.resolve("fw213-hotshoe-live")
        try {
            // Stage fresh component JARs + release configs + stock 2.13 NOR Flash without hardcoded paths
            val compDir = workRoot.resolve("compoments")
            val cfgCompDir = workRoot.resolve("configs/components")
            Files.createDirectories(compDir)
            Files.createDirectories(cfgCompDir)
            Files.list(compFixture.resolve("compoments")).use { stream ->
                stream.filter { it.fileName.toString().endsWith(".jar") }.forEach { jar ->
                    Files.copy(jar, compDir.resolve(jar.fileName), StandardCopyOption.REPLACE_EXISTING)
                }
            }
            val releaseOverrides = project.resolve("tools/release/component-configs")
            Files.walk(releaseOverrides).use { stream ->
                stream.filter { Files.isRegularFile(it) }.forEach { src ->
                    val rel = releaseOverrides.relativize(src)
                    val isAsset = rel.toString().endsWith(".jpg") || rel.toString().endsWith(".png") ||
                        rel.toString().endsWith(".bin") || rel.toString().endsWith(".img")
                    val dest = (if (isAsset) compDir else cfgCompDir).resolve(rel)
                    Files.createDirectories(dest.parent)
                    Files.copy(src, dest, StandardCopyOption.REPLACE_EXISTING)
                }
            }
            copyDirectory(project.resolve("tools/release/discovery"), workRoot.resolve("configs/discovery"))
            Files.createDirectories(workRoot.resolve("configs/firmware"))
            Files.copy(
                project.resolve("catalog/compiled/catalog.json"),
                workRoot.resolve("configs/catalog.compiled.json"),
                StandardCopyOption.REPLACE_EXISTING,
            )
            val metaTarget = workRoot.resolve("configs/firmware/gfx100s-213-release.yaml")
            if (Files.isRegularFile(releaseMeta)) {
                Files.copy(releaseMeta, metaTarget, StandardCopyOption.REPLACE_EXISTING)
            } else {
                com.github.nyabanban.fuji.emulator.catalog.main(
                    arrayOf(
                        "--export-firmware-metadata",
                        workRoot.resolve("configs/catalog.compiled.json").toString(),
                        metaTarget.toString(),
                        "soc-sd-host=gfx100s-sd-host-uhs-phy-experimental-v9",
                        "soc-vglib-init=lcdc-functional-experimental-v1",
                        "soc-isp=isp-banks-movie-capture-v3",
                        "soc-jpeg=soc-jpeg-codec-experimental-v2",
                        "soc-panel=panel-init-repeatable-a8000-experimental-v2",
                        "soc-uart=pl011-multi-uart-experimental-v1",
                        "soc-system-control=retained-banks-usb-dwc3-experimental-v2",
                    ),
                )
            }

            // Prepare 64 MiB NOR image (prefer factory template if present, else generate cleanly from GXUP0004.DAT)
            val liveNor = workRoot.resolve("flash/nor-flash.bin")
            Files.createDirectories(liveNor.parent)
            if (Files.isRegularFile(factoryNor)) {
                Files.copy(factoryNor, liveNor, StandardCopyOption.REPLACE_EXISTING)
            } else {
                NorFlashTool.flashDatIntoNor(firmwareDat, liveNor, preserveCalibration = false)
            }
            Formats.atomicYaml(
                cfgCompDir.resolve("flash-image/flash-image.yaml"),
                mapOf("imageProfile" to "raw-nor-image-v1", "imageFile" to "nor-flash.bin", "writable" to true),
            )

            // Attach EF-X500 on hotshoe-flash
            Formats.atomicYaml(
                cfgCompDir.resolve("hotshoe-flash/hotshoe-flash.yaml"),
                mapOf(
                    "profile" to FlashProfile.EF_X500_TTL_HSS.name,
                    "mode" to FlashMode.TTL.name,
                    "syncMode" to FlashSyncMode.FRONT_CURTAIN.name,
                    "manualPowerRatio" to 1.0,
                    "fecEv" to 0.0,
                    "zoomMm" to 50,
                    "autoFollowLensZoom" to true,
                    "headPitchDeg" to 0.0,
                    "initialChargeFraction" to 1.0,
                ),
            )

            val baseRelease = Formats.read(project.resolve("tools/release/emulator-release-linux.yaml"))
            val launchConfig = LinkedHashMap<String, Any>(baseRelease).apply {
                remove("realTimePacer")
                remove("telemetry")
                remove("factoryFlashFile")
                remove("bootRomFile")
                put("audio", false)
                put("components", "compoments")
                put("componentConfigs", "configs/components")
                put("addressDictionary", "configs/catalog.compiled.json")
                put("firmwareMetadata", "configs/firmware/gfx100s-213-release.yaml")
                put("norFlashFile", "flash/nor-flash.bin")
                put("httpPort", 0)
                put("cpuEngine", "dynarmic")
                put("dynarmicLibrary", dynLib!!.toAbsolutePath().toString())
                put("nativeLibrary", "unused.so")
                put("instructionBudget", "unlimited")
            }

            fun stepBy(rt: EmulatorRuntime, deltaAttempts: Long) {
                rt.owner.submit {
                    val target = rt.session.checkpointAttempts() + deltaAttempts
                    while (rt.session.checkpointAttempts() < target) {
                        if (!rt.session.stepFast()) break
                    }
                }.join()
            }

            fun readU32(rt: EmulatorRuntime, addr: Long): Int = rt.owner.submit {
                val mem = requireNotNull(rt.host.ports.find("cpu.memory", DmaMemory::class.java))
                val b = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN)
                mem.read(addr, b)
                b.getInt(0)
            }.join()

            fun tap(rt: EmulatorRuntime, key: String, hold: Long = 5_000_000L, settle: Long = 45_000_000L) {
                rt.owner.submit { rt.host.patchLatestDirect("buttons", mapOf(key to true), persistToDisk = false) }.join()
                stepBy(rt, hold)
                rt.owner.submit { rt.host.patchLatestDirect("buttons", mapOf(key to false), persistToDisk = false) }.join()
                stepBy(rt, settle)
            }

            EmulatorRuntime(workRoot, launchConfig, telemetryDisabled = true).use { rt ->
                rt.owner.submit { rt.session.initialize() }.join()

                // Cold boot to OOBE (0x0421)
                for (i in 0 until 75) {
                    stepBy(rt, 12_000_000L)
                    if (readU32(rt, 0x01CC6424L) == 0x0421) break
                }
                assertEquals(0x0421, readU32(rt, 0x01CC6424L), "Expected FW 2.13 to boot to OOBE 0x0421")
                stepBy(rt, 50_000_000L)

                // Complete OOBE -> LiveView 0x0100 where FW 2.13 initializes hot-shoe UART0 + SPI3
                tap(rt, "menu")
                tap(rt, "down", 5_000_000L, 25_000_000L)
                tap(rt, "down", 5_000_000L, 25_000_000L)
                tap(rt, "menu")
                tap(rt, "up", 4_000_000L, 12_000_000L)
                tap(rt, "menu")
                tap(rt, "menu")

                for (i in 0 until 45) {
                    stepBy(rt, 10_000_000L)
                    if (readU32(rt, 0x01CC6424L) == 0x0100) break
                }
                assertEquals(0x0100, readU32(rt, 0x01CC6424L), "Expected FW 2.13 STILL LiveView 0x0100 after OOBE")
                val beforePlug = assertNotNull(
                    rt.owner.submit {
                        rt.host.ports.find(FlashControlPort.PORT_NAME, FlashControlPort::class.java)?.telemetry()
                    }.join(),
                )
                assertTrue(beforePlug.spiTransactions >= 50L, "Expected stock FW 2.13 SPI3 polling at LiveView 0x0100, got ${beforePlug.spiTransactions}")

                // Exercise live hot-plug edge (DETACHED -> EF_X500) in STILL HUD 0x0100 and confirm SPI3 polling resumes cleanly
                rt.owner.submit {
                    rt.host.patchLatestDirect("hotshoe-flash", mapOf("profile" to FlashProfile.DETACHED.name), persistToDisk = false)
                }.join()
                stepBy(rt, 25_000_000L)
                rt.owner.submit {
                    rt.host.patchLatestDirect(
                        "hotshoe-flash",
                        mapOf("profile" to FlashProfile.EF_X500_TTL_HSS.name, "mode" to FlashMode.TTL.name),
                        persistToDisk = false,
                    )
                }.join()
                stepBy(rt, 50_000_000L)

                val status = rt.owner.submit { rt.session.state()["status"].toString() }.join()
                val scr = readU32(rt, 0x01CC6424L)
                val tel = assertNotNull(
                    rt.owner.submit {
                        rt.host.ports.find(FlashControlPort.PORT_NAME, FlashControlPort::class.java)?.telemetry()
                    }.join(),
                )
                println("[FW213-HOTSHOE] status=$status scr=0x${scr.toString(16)} beforePlugSpi=${beforePlug.spiTransactions} afterPlugSpi=${tel.spiTransactions} flashes=${tel.mainFlashesFired} thermal=${tel.thermalLockout} ready=${tel.gpio11Pin10Ready} tel=$tel")
                assertEquals("running", status, "Stock FW 2.13 must remain running cleanly with EF_X500_TTL_HSS attached")
                assertEquals(0x0100, scr, "Expected FW 2.13 STILL LiveView 0x0100")
                assertTrue(tel.attached && tel.gpio12Pin4High, "Hot-shoe flash must remain attached and GPIO(12,4) HIGH")
                assertTrue(tel.gpio11Pin10Ready, "Hot-shoe flash Ready line GPIO(11,10) must stay HIGH during idle LiveView")
                assertFalse(tel.thermalLockout, "Idle LiveView TG_ACT must not misfire flash into thermal lockout")
                assertEquals(0L, tel.mainFlashesFired, "Idle LiveView TG_ACT must not spuriously discharge main xenon capacitor")
                assertTrue(tel.spiTransactions > beforePlug.spiTransactions, "Expected live SPI3 polling to continue after hot-plug")
                assertEquals(FlashProtocolMode.MODERN_MODE2, tel.protocolMode)
                assertEquals(0L, tel.spiCrcErrors, "Zero SPI3 CRC errors expected during live boot")
                assertEquals(0L, tel.uartChecksumErrors, "Zero UART0 checksum errors expected during live boot")
            }
        } finally {
            compFixture.toFile().deleteRecursively()
        }
    }
}
