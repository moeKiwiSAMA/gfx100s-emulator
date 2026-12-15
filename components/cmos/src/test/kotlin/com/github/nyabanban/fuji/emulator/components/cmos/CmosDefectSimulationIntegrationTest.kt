package com.github.nyabanban.fuji.emulator.components.cmos

import com.github.nyabanban.fuji.emulator.api.*
import com.github.nyabanban.fuji.emulator.api.cmos.*
import java.awt.Color
import java.awt.image.BufferedImage
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files
import java.nio.file.Path
import javax.imageio.ImageIO
import kotlin.test.Test
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertNull
import kotlin.test.assertTrue

class CmosDefectSimulationIntegrationTest {
    private class Harness(private val rootDirectory: Path) {
        lateinit var sensorPort: SensorPort
        var registerCount: Int = 0
        val context = object : ComponentContext {
            override val directory: Path = rootDirectory
            override val clock = EmulationClock { 0L }
            override val ports = object : Ports {
                override fun <T : Any> register(owner: String, name: String, type: Class<T>, port: T) {
                    registerCount++
                    assertEquals("cmos", owner)
                    assertEquals("cmos", name)
                    assertEquals<Class<*>>(SensorPort::class.java, type)
                    sensorPort = port as SensorPort
                }
                override fun <T : Any> find(name: String, type: Class<T>): T? = null
                override fun removeOwner(owner: String) {}
            }
            override val events = object : EventChannel {
                override fun publish(event: ComponentEvent) {}
                override fun subscribe(listener: (ComponentEvent) -> Unit): AutoCloseable = AutoCloseable {}
            }
            override fun dataPath(relative: String): Path {
                val resolved = rootDirectory.resolve(relative).normalize()
                require(resolved.startsWith(rootDirectory) && resolved != rootDirectory) { "path outside directory" }
                return resolved
            }
        }
    }

    private fun withTempDir(action: (Path) -> Unit) {
        val dir = Files.createTempDirectory("cmos-defect-integration-")
        try {
            action(dir)
        } finally {
            Files.walk(dir).sorted(Comparator.reverseOrder()).forEach { Files.deleteIfExists(it) }
        }
    }

    private fun writeFlatGrayJpeg(path: Path, gray: Int = 128) {
        val img = BufferedImage(128, 72, BufferedImage.TYPE_INT_RGB)
        val g = img.createGraphics()
        g.color = Color(gray, gray, gray)
        g.fillRect(0, 0, img.width, img.height)
        g.dispose()
        check(ImageIO.write(img, "jpg", path.toFile()))
    }

    private val defaultExposure = Exposure(
        startTick = 100L,
        durationNanos = 1000L,
        iso = 100,
        lens = LensParameters("GF63mmF2.8", 63.0, 2.8, 1.0, 0.9, 0.0),
    )

    @Test
    fun disabledIsZeroCostNoOpAndEnabledInjectsExactLoadedDefects() = withTempDir { dir ->
        writeFlatGrayJpeg(dir.resolve("flat.jpg"))
        val factory = CmosFactory()
        val h = Harness(dir)
        val cmos = factory.create(
            h.context,
            mapOf("sourceKind" to "JPEG", "sourceFile" to "flat.jpg", "loop" to true),
        )
        assertEquals(1, h.registerCount, "CmosFactory must preserve single SensorPort registration contract")
        val defectPort = h.sensorPort as? CmosDefectPort
        assertNotNull(defectPort, "Cmos component must implement CmosDefectPort alongside SensorPort")
        assertFalse(defectPort.cmosDefectEnabled)
        assertNull(defectPort.activeDefectModel())

        // Baseline exposure with defects disabled
        val baselineBuf = ByteBuffer.allocate(1024 * 576 * 2).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(1024 * 576 * 2, h.sensorPort.expose(defaultExposure, baselineBuf))
        val baselineBytes = baselineBuf.array().copyOf()

        // Create a 1024x576 14-bit defect config and save it inside component dir
        val defectConfig = CmosDefectConfig(
            seed = 42L,
            sensorWidth = 1024,
            sensorHeight = 576,
            bitDepth = 14,
            defects = listOf(
                CmosDefectPixel(10, 12, CmosDefectType.HOT, 16383),
                CmosDefectPixel(50, 60, CmosDefectType.DEAD, 0),
                CmosDefectPixel(200, 300, CmosDefectType.STUCK, 8192),
            ),
        )
        CmosDefectConfigCodec.save(dir.resolve("defects-1024.json"), defectConfig)

        // Loading path with cmosDefectEnabled=false keeps exposure bit-identical (zero-cost no-op!)
        val disabledPatch = mapOf(
            "cmosDefectEnabled" to false,
            "cmosDefectConfigPath" to "defects-1024.json",
        )
        cmos.validateSettings(disabledPatch)
        cmos.applySettings(disabledPatch)
        assertNull(defectPort.activeDefectModel())
        val stillCleanBuf = ByteBuffer.allocate(1024 * 576 * 2).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(1024 * 576 * 2, h.sensorPort.expose(defaultExposure, stillCleanBuf))
        assertContentEquals(baselineBytes, stillCleanBuf.array())

        // Enabling defects injects ONLY the 3 configured pixels in-place!
        val enablePatch = mapOf("cmosDefectEnabled" to true)
        cmos.validateSettings(enablePatch)
        cmos.applySettings(enablePatch)
        assertTrue(defectPort.cmosDefectEnabled)
        assertEquals(3, cmos.state()["cmosDefectCount"])
        assertEquals(1, cmos.state()["cmosDefectHotActive"])
        assertEquals(1, cmos.state()["cmosDefectDeadActive"])
        assertEquals(1, cmos.state()["cmosDefectStuckActive"])

        val defectedBuf = ByteBuffer.allocate(1024 * 576 * 2).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(1024 * 576 * 2, h.sensorPort.exposeStill(defaultExposure, defectedBuf))
        val defectedBytes = defectedBuf.array()

        val expected16 = mapOf(
            (12 * 1024 + 10) to CmosDefectInjector.scaleDn(16383, 14, 16),
            (60 * 1024 + 50) to CmosDefectInjector.scaleDn(0, 14, 16),
            (300 * 1024 + 200) to CmosDefectInjector.scaleDn(8192, 14, 16),
        )
        var diffPixels = 0
        for (idx in 0 until 1024 * 576) {
            val baseVal = (baselineBytes[idx * 2].toInt() and 0xFF) or ((baselineBytes[idx * 2 + 1].toInt() and 0xFF) shl 8)
            val gotVal = (defectedBytes[idx * 2].toInt() and 0xFF) or ((defectedBytes[idx * 2 + 1].toInt() and 0xFF) shl 8)
            val exp = expected16[idx]
            if (exp != null) {
                assertEquals(exp, gotVal, "Defective pixel #$idx mismatch")
                diffPixels++
            } else {
                assertEquals(baseVal, gotVal, "Healthy pixel #$idx must remain untouched")
            }
        }
        assertEquals(3, diffPixels)

        // Save active config via CmosDefectPort and verify round-trip
        val exported = defectPort.saveActiveDefectConfig(dir.resolve("exported.json"))
        assertEquals(defectConfig, CmosDefectConfigCodec.load(exported))

        // Invalid path / path traversal rejected atomically without mutating live state
        val stateBeforeError = cmos.state()
        assertFailsWith<IllegalArgumentException> {
            cmos.validateSettings(mapOf("cmosDefectConfigPath" to "../escape.json"))
        }
        assertFailsWith<IllegalArgumentException> {
            cmos.validateSettings(mapOf("cmosDefectConfigPath" to "does-not-exist.json"))
        }
        assertEquals(stateBeforeError, cmos.state())

        // Snapshot round-trip preserves defect config
        val snap = (cmos as StatefulComponent).saveSnapshot()
        val h2 = Harness(dir)
        val cmos2 = factory.create(h2.context, mapOf("sourceKind" to "JPEG", "sourceFile" to "", "loop" to false)) as StatefulComponent
        cmos2.restoreSnapshot(snap)
        assertEquals(cmos.state(), cmos2.state())
        val restoredBuf = ByteBuffer.allocate(1024 * 576 * 2).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(1024 * 576 * 2, h2.sensorPort.exposeStill(defaultExposure, restoredBuf))
        assertContentEquals(defectedBytes, restoredBuf.array())

        cmos.close()
        cmos2.close()
    }

    @Test
    fun fullResConfigLoadsFromAbsolutePathAndKeepsExposeStillUnsmearedForIsp() = withTempDir { dir ->
        writeFlatGrayJpeg(dir.resolve("flat.jpg"))
        val extDir = Files.createTempDirectory("cmos-defect-ext-")
        try {
            val fullResCfg = CmosDefectGenerator.generate(
                CmosDefectGenerationParams(
                    seed = 9001L,
                    sensorWidth = 11648,
                    sensorHeight = 8736,
                    bitDepth = 14,
                    hotCount = 200,
                    deadCount = 100,
                    stuckCount = 50,
                    avoidPdaf = true,
                ),
            )
            val extFile = extDir.resolve("imx461-defects.json")
            CmosDefectConfigCodec.save(extFile, fullResCfg)

            val factory = CmosFactory()
            val h = Harness(dir)
            val cmos = factory.create(
                h.context,
                mapOf("sourceKind" to "JPEG", "sourceFile" to "flat.jpg", "loop" to true),
            )
            val baseBuf = ByteBuffer.allocate(1024 * 576 * 2).order(ByteOrder.LITTLE_ENDIAN)
            h.sensorPort.exposeStill(defaultExposure, baseBuf)
            val baseBytes = baseBuf.array().copyOf()

            val patch = mapOf(
                "cmosDefectEnabled" to true,
                "cmosDefectConfigPath" to extFile.toString(),
            )
            cmos.validateSettings(patch)
            cmos.applySettings(patch)
            val defectPort = h.sensorPort as CmosDefectPort
            val activeModel = assertNotNull(defectPort.activeDefectModel())
            assertEquals(350, activeModel.size)
            assertEquals(11648, activeModel.sensorWidth)
            assertEquals(8736, activeModel.sensorHeight)

            // Full-res defect map leaves 1024x576 exposeStill clean (no 11x15 upscale smearing!),
            // while LiveView expose() projects defects onto the 1024x576 preview buffer.
            val stillBuf = ByteBuffer.allocate(1024 * 576 * 2).order(ByteOrder.LITTLE_ENDIAN)
            h.sensorPort.exposeStill(defaultExposure, stillBuf)
            assertContentEquals(baseBytes, stillBuf.array())

            val lvBuf = ByteBuffer.allocate(1024 * 576 * 2).order(ByteOrder.LITTLE_ENDIAN)
            h.sensorPort.expose(defaultExposure, lvBuf)
            assertFalse(baseBytes.contentEquals(lvBuf.array()), "LiveView expose() should project full-res defects")

            cmos.close()
        } finally {
            Files.walk(extDir).sorted(Comparator.reverseOrder()).forEach { Files.deleteIfExists(it) }
        }
    }

    @Test
    fun proceduralSettingsAndSystemPropertyStartupConfigureDefectModel() = withTempDir { dir ->
        writeFlatGrayJpeg(dir.resolve("flat.jpg"))
        val factory = CmosFactory()
        val h1 = Harness(dir)
        val cmos1 = factory.create(
            h1.context,
            mapOf(
                "sourceKind" to "JPEG",
                "sourceFile" to "flat.jpg",
                "loop" to true,
                "cmosDefectEnabled" to true,
                "cmosDefectSeed" to 777L,
                "cmosDefectHotCount" to 40L,
                "cmosDefectDeadCount" to 25L,
                "cmosDefectStuckCount" to 15L,
                "cmosDefectAvoidPdaf" to true,
            ),
        )
        val port1 = h1.sensorPort as CmosDefectPort
        val model1 = assertNotNull(port1.activeDefectModel())
        assertEquals(80, model1.size)
        assertEquals(40, model1.hotCount)
        assertEquals(25, model1.deadCount)
        assertEquals(15, model1.stuckCount)

        val savedFile = port1.saveActiveDefectConfig(dir.resolve("prop-defects.json"))
        cmos1.close()

        val prevCfgProp = System.getProperty("fuji.cmos.defectConfig")
        val prevEnProp = System.getProperty("fuji.cmos.defectEnabled")
        try {
            System.setProperty("fuji.cmos.defectConfig", savedFile.toString())
            System.setProperty("fuji.cmos.defectEnabled", "true")
            val h2 = Harness(dir)
            val cmos2 = factory.create(
                h2.context,
                mapOf("sourceKind" to "JPEG", "sourceFile" to "flat.jpg", "loop" to true),
            )
            val port2 = h2.sensorPort as CmosDefectPort
            val model2 = assertNotNull(port2.activeDefectModel())
            assertTrue(port2.cmosDefectEnabled)
            assertEquals(model1.contentHash, model2.contentHash)
            assertEquals(80, cmos2.state()["cmosDefectCount"])
            cmos2.close()
        } finally {
            if (prevCfgProp == null) System.clearProperty("fuji.cmos.defectConfig") else System.setProperty("fuji.cmos.defectConfig", prevCfgProp)
            if (prevEnProp == null) System.clearProperty("fuji.cmos.defectEnabled") else System.setProperty("fuji.cmos.defectEnabled", prevEnProp)
        }
    }

    @Test
    fun darkFieldAndFlatFieldScenesExposeCleanlyAndCombineWithDefects() = withTempDir { dir ->
        val factory = CmosFactory()
        val h = Harness(dir)
        val cmos = factory.create(
            h.context,
            mapOf("sourceKind" to "optical-scene", "sourceFile" to "scene://dark-field", "loop" to true),
        )
        val defectConfig = CmosDefectConfig(
            seed = 123L,
            sensorWidth = 1024,
            sensorHeight = 576,
            bitDepth = 14,
            defects = listOf(
                CmosDefectPixel(100, 100, CmosDefectType.HOT, 16383),
                CmosDefectPixel(200, 200, CmosDefectType.DEAD, 0),
            ),
        )
        CmosDefectConfigCodec.save(dir.resolve("cal-defects.json"), defectConfig)

        // 1. Pure dark-field without defects -> uniform dark floor
        val darkClean = ByteBuffer.allocate(1024 * 576 * 2).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(1024 * 576 * 2, h.sensorPort.expose(defaultExposure, darkClean))
        val darkMeanClean = (0 until 1024 * 576).map { darkClean.getShort(it * 2).toInt() and 0xFFFF }.average()
        assertTrue(darkMeanClean < 256.0, "Dark-field mean should stay near black floor (got $darkMeanClean)")

        // 2. Dark-field + defects enabled -> HOT pixel spikes sharply above dark floor
        val defectPatch = mapOf("cmosDefectEnabled" to true, "cmosDefectConfigPath" to "cal-defects.json")
        cmos.validateSettings(defectPatch)
        cmos.applySettings(defectPatch)
        val darkDef = ByteBuffer.allocate(1024 * 576 * 2).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(1024 * 576 * 2, h.sensorPort.expose(defaultExposure, darkDef))
        val hotVal = darkDef.getShort((100 * 1024 + 100) * 2).toInt() and 0xFFFF
        assertEquals(CmosDefectInjector.scaleDn(16383, 14, 16), hotVal)

        // 3. Flat-field with radial vignetting + defects -> bright center, darker corners, DEAD pixel drops to 0
        val flatPatch = mapOf("sourceKind" to "optical-scene", "sourceFile" to "scene://flat-field?level=0.6&vignette=0.25", "loop" to true)
        cmos.validateSettings(flatPatch)
        cmos.applySettings(flatPatch)
        val flatDef = ByteBuffer.allocate(1024 * 576 * 2).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(1024 * 576 * 2, h.sensorPort.expose(defaultExposure, flatDef))
        val centerVal = flatDef.getShort((288 * 1024 + 512) * 2).toInt() and 0xFFFF
        val cornerVal = flatDef.getShort((4 * 1024 + 4) * 2).toInt() and 0xFFFF
        val deadVal = flatDef.getShort((200 * 1024 + 200) * 2).toInt() and 0xFFFF
        assertTrue(centerVal > 20000, "Flat-field center should be bright (got $centerVal)")
        assertTrue(centerVal > cornerVal + 2000, "Flat-field vignette should darken corners (center=$centerVal corner=$cornerVal)")
        assertEquals(0, deadVal, "DEAD pixel must drop to 0 in flat-field readout")

        // 4. Invalid query parameters rejected cleanly
        assertFailsWith<IllegalArgumentException> {
            cmos.validateSettings(mapOf("sourceKind" to "optical-scene", "sourceFile" to "scene://flat-field?vignette=2.0"))
        }
        assertFailsWith<IllegalArgumentException> {
            cmos.validateSettings(mapOf("sourceKind" to "optical-scene", "sourceFile" to "scene://dark-field?level=0.9"))
        }
        cmos.close()
    }

    @Test
    fun bank14StockDpcHelperSeeds123694TopAndBotDefectsWhileDefaultRemainsEmpty() = withTempDir { dir ->
        val factory = CmosFactory()
        val hDefault = Harness(dir)
        val cmosDefault = factory.create(hDefault.context, mapOf("sourceKind" to "JPEG", "sourceFile" to "", "loop" to false))
        assertNull((hDefault.sensorPort as CmosDefectPort).activeDefectModel(), "Default CMOS defect model must stay EMPTY")
        cmosDefault.close()

        val cfg = CmosFactory.buildBank14StockDpcConfig()
        assertEquals(123_694, cfg.defects.size)
        val topCount = cfg.defects.count { it.y < 4368 }
        val botCount = cfg.defects.count { it.y >= 4368 }
        assertEquals(61_900, topCount)
        assertEquals(61_794, botCount)
        assertTrue(cfg.defects.none { CmosDefectConfig.isPdafSite(it.x, it.y) })

        val hSeeded = Harness(dir)
        val cmosSeeded = factory.create(
            hSeeded.context,
            mapOf(
                "sourceKind" to "JPEG",
                "sourceFile" to "",
                "loop" to false,
                "cmosDefectEnabled" to true,
                "cmosDefectConfigPath" to CmosFactory.BANK14_STOCK_DPC_PROFILE,
            ),
        )
        val active = assertNotNull((hSeeded.sensorPort as CmosDefectPort).activeDefectModel())
        assertEquals(123_694, active.size)
        cmosSeeded.close()
    }
}
