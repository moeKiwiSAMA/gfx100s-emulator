package com.github.nyabanban.fuji.emulator.components.cmos

import com.github.nyabanban.fuji.emulator.api.*
import org.junit.jupiter.api.Test
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files
import java.nio.file.Path
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicLong
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.atan
import kotlin.math.exp
import kotlin.math.sqrt
import kotlin.test.*

class FlashOpticalIlluminationTest {
    private class TestFlashBus : FlashOpticalIlluminationPort {
        private val ring = ArrayDeque<FlashEmissionEvent>(64)
        private val listeners = CopyOnWriteArrayList<(FlashEmissionEvent) -> Unit>()
        private val rev = AtomicLong(0L)
        private var seq = 0L

        fun emit(
            kind: FlashBurstKind = FlashBurstKind.MAIN_FLASH,
            syncMode: FlashSyncMode = FlashSyncMode.FRONT_CURTAIN,
            nominalTick: Long,
            syncOffsetUs: Double = 0.0,
            durationUs: Double = 2_400.0,
            powerRatio: Double = 1.0,
            zoomMm: Int = 45,
            headPitchDeg: Double = 0.0,
            misfired: Boolean = false,
            baseGn105: Double = 50.0,
        ): FlashEmissionEvent {
            val isHss = kind == FlashBurstKind.HSS_FP_TRAIN
            val effPower = if (misfired) 0.0 else powerRatio
            val bounceAtten = if (headPitchDeg <= 0.5) 1.0 else {
                val rad = Math.toRadians(headPitchDeg.coerceIn(0.0, 90.0))
                (kotlin.math.cos(rad) * 0.62 + kotlin.math.sin(rad) * 0.36).coerceIn(0.28, 1.0)
            }
            val hssLoss = if (isHss) (1.0 / sqrt((durationUs / 950.0).coerceAtLeast(1.0))).coerceIn(0.15, 0.75) else 1.0
            val effGn = if (misfired) 0.0 else {
                baseGn105 * sqrt(zoomMm / 105.0) * sqrt(effPower) * hssLoss * bounceAtten
            }
            val startTick = (nominalTick + (syncOffsetUs * 54.0)).toLong().coerceAtLeast(0L)
            val evt = FlashEmissionEvent(
                sequence = ++seq,
                kind = kind,
                syncMode = syncMode,
                startTick = startTick,
                nominalTriggerTick = nominalTick,
                durationUs = if (misfired) 0.0 else durationUs,
                quenchDurationUs = if (misfired) 0.0 else durationUs,
                isHssTrain = isHss,
                hssFrequencyHz = if (isHss) 40_000.0 else 0.0,
                energyJoules = if (misfired) 0.0 else 80.0 * effPower,
                powerRatio = effPower,
                effectiveGuideNumberMeters = effGn,
                beamHalfAngleDeg = atan(21.6 / zoomMm.toDouble()) * (180.0 / PI),
                zoomMm = zoomMm,
                headPitchDeg = headPitchDeg,
                bounceAttenuation = bounceAtten,
                colorTempKelvin = 5_600.0,
                spectralWeightsRgb = xenon5600Rgb(),
                capacitorVoltageBeforeV = 330.0,
                capacitorVoltageAfterV = if (misfired) 330.0 else 330.0 * sqrt(1.0 - effPower * 0.96),
                misfired = misfired,
            )
            while (ring.size >= 64) ring.removeFirst()
            ring.addLast(evt)
            rev.incrementAndGet()
            listeners.forEach { it(evt) }
            return evt
        }

        override fun recentEmissions(maxCount: Int): List<FlashEmissionEvent> =
            if (maxCount <= 0 || ring.isEmpty()) emptyList() else ring.takeLast(maxCount)

        override fun emissionsOverlapping(startTick: Long, endTick: Long): List<FlashEmissionEvent> =
            ring.filter { evt ->
                if (evt.misfired || evt.energyJoules <= 0.0) return@filter false
                val end = evt.startTick + (evt.durationUs * 54.0).toLong().coerceAtLeast(1L)
                end >= startTick && evt.startTick <= endTick
            }

        override fun latestEmission(): FlashEmissionEvent? = ring.lastOrNull()

        override fun addEmissionListener(listener: (FlashEmissionEvent) -> Unit): AutoCloseable {
            listeners.add(listener)
            return AutoCloseable { listeners.remove(listener) }
        }

        override fun currentRevision(): Long = rev.get()
    }

    private class TestShutterPort(
        override val enabled: Boolean = true,
        var curtainTravelUs: Long = 4_000L,
        var rollingReadoutUs: Long = 125_000L,
    ) : ShutterPort {
        private val listeners = CopyOnWriteArrayList<(ShutterXSyncEvent) -> Unit>()
        var mode: ShutterMode = ShutterMode.IDLE
        var lastActuationTick: Long? = null

        fun fireXSync(tick: Long, curtain: ShutterXSyncCurtain, mode: ShutterMode = ShutterMode.MECHANICAL) {
            this.mode = mode
            this.lastActuationTick = tick
            val evt = ShutterXSyncEvent(tick, curtain, mode, curtainTravelUs, rollingReadoutUs)
            listeners.forEach { it(evt) }
        }

        override val cam1High: Boolean = false
        override val cam2High: Boolean = false
        override val curtainHigh: Boolean = false
        override fun onMotor1PwmChanged(running: Boolean, tick: Long) = Unit
        override fun onMotor2HBridgeChanged(pin7High: Boolean, pin8High: Boolean, tick: Long) = Unit
        override fun onTgActRising(tick: Long) = Unit
        override fun onMechanicalCurtainStroke(tick: Long) = Unit
        override fun nextDeadline(): Long? = null
        override fun advanceToTick(tick: Long): Boolean = false

        override fun telemetry(): ShutterTelemetry = ShutterTelemetry(
            mode = mode,
            cam1High = false,
            cam2High = false,
            curtainHigh = false,
            motor1Running = false,
            motor2Running = false,
            motor2Direction = 0,
            cam1Cycles = 0L,
            cam2Cycles = 0L,
            curtainPulses = 0L,
            tgActCount = 0L,
            shutterCount = 0L,
            mechanicalCount = 0L,
            efcsCount = 0L,
            electronicCount = 0L,
            curtainTravelUs = curtainTravelUs,
            rollingReadoutUs = rollingReadoutUs,
            readoutActive = false,
            lastActuationTick = lastActuationTick,
            readoutCompleteTick = null,
        )

        override fun addXSyncListener(listener: (ShutterXSyncEvent) -> Unit): AutoCloseable {
            listeners.add(listener)
            return AutoCloseable { listeners.remove(listener) }
        }
    }

    /**
     * Lightweight [OpticalSceneFilter] + [LensPort] test double verifying GPU 3D fast-path bypass,
     * linear-radiance illumination handoff, and fused ISP YUV delivery without external module deps.
     */
    private class SpyOpticalLens(
        private var currentParams: LensParameters = LensParameters("GF45", 45.0, 4.0, 2.5, 0.9, 0.0),
        private val ambientFrameProvider: (() -> LinearRadianceFrame)? = null,
    ) : LensPort, OpticalSceneFilter {
        var gpu3dBayerCalls = 0
        var gpu3dIspCalls = 0
        var radianceBayerCalls = 0
        var radianceIspCalls = 0
        var lastRadianceFrame: LinearRadianceFrame? = null

        override fun parameters(): LensParameters = currentParams
        override val enabled: Boolean = true
        override fun opticalStateVersion(): Long = 1L
        override fun supportsFusedIspStats(): Boolean = true
        override fun supportsGpuScene3d(): Boolean = true

        override fun tryFilterGpuScene3dToBayer(
            spec: GpuScene3dRenderSpec,
            exposure: Exposure,
            geometry: SensorGeometry,
            destination: ByteBuffer,
            frameIndex: Long,
        ): Int {
            gpu3dBayerCalls++
            val ambient = ambientFrameProvider?.invoke()
            if (ambient != null) {
                SceneFrameCodec.writeLinearRadianceToBayer(ambient, exposure, geometry, destination)
            } else {
                destination.position(destination.position() + geometry.width * geometry.height * 2)
            }
            return geometry.width * geometry.height * 2
        }

        override fun filterRadianceFrame(
            frame: LinearRadianceFrame,
            exposure: Exposure,
            geometry: SensorGeometry,
            destination: ByteBuffer,
            frameIndex: Long,
        ): Int {
            radianceBayerCalls++
            lastRadianceFrame = frame
            SceneFrameCodec.writeLinearRadianceToBayer(frame, exposure, geometry, destination)
            return geometry.width * geometry.height * 2
        }

        override fun filterLinearRgbToBayer(
            srcWidth: Int,
            srcHeight: Int,
            red: FloatArray,
            green: FloatArray,
            blue: FloatArray,
            depthMeters: FloatArray?,
            exposure: Exposure,
            geometry: SensorGeometry,
            destination: ByteBuffer,
            frameIndex: Long,
        ): Int = filterRadianceFrame(
            frame = LinearRadianceFrame(srcWidth, srcHeight, red, green, blue, depthMeters),
            exposure = exposure,
            geometry = geometry,
            destination = destination,
            frameIndex = frameIndex,
        )

        override fun tryFilterGpuScene3dToIspYuv(
            spec: GpuScene3dRenderSpec,
            geometry: SensorGeometry,
            request: LiveViewIspFusionRequest,
            outYOrPacked: ByteArray,
            outUvPlane: ByteArray?,
            frameIndex: Long,
        ): Boolean {
            gpu3dIspCalls++
            val ambient = ambientFrameProvider?.invoke()
            if (ambient != null) {
                return renderRadianceToUyvy(ambient, request, outYOrPacked)
            }
            outYOrPacked.fill(0x20.toByte())
            return true
        }

        override fun tryFilterRadianceToIspYuv(
            frame: LinearRadianceFrame,
            geometry: SensorGeometry,
            request: LiveViewIspFusionRequest,
            outYOrPacked: ByteArray,
            outUvPlane: ByteArray?,
            frameIndex: Long,
        ): Boolean {
            radianceIspCalls++
            lastRadianceFrame = frame
            return renderRadianceToUyvy(frame, request, outYOrPacked)
        }

        private fun renderRadianceToUyvy(
            frame: LinearRadianceFrame,
            request: LiveViewIspFusionRequest,
            outYOrPacked: ByteArray,
        ): Boolean {
            val gain = SceneFrameCodec.exposureGain(request.exposure)
            val w = request.dstWidth
            val h = request.dstHeight
            val stride = request.dstStrideBytes
            for (y in 0 until h) {
                val sy = (y * frame.height) / h
                for (x in 0 until w) {
                    val sx = (x * frame.width) / w
                    val idx = sy * frame.width + sx
                    val lum = (0.2126 * frame.red[idx] + 0.7152 * frame.green[idx] + 0.0722 * frame.blue[idx]) * gain
                    val y8 = (lum.coerceIn(0.0, 1.0) * 235.0 + 16.0).toInt().coerceIn(0, 255)
                    val off = y * stride + x * 2
                    outYOrPacked[off] = 0x80.toByte()
                    outYOrPacked[off + 1] = y8.toByte()
                }
            }
            return true
        }
    }

    private class Harness(
        private val dir: Path,
        val flashBus: TestFlashBus = TestFlashBus(),
        val shutter: TestShutterPort? = null,
        val lens: SpyOpticalLens? = null,
    ) {
        var currentTick: Long = 0L
        lateinit var sensor: SensorPort
        lateinit var component: HardwareComponent

        val context = object : ComponentContext {
            override val directory: Path = dir
            override val clock = EmulationClock { currentTick }
            override val ports = object : Ports {
                private val custom = linkedMapOf<String, Any>()

                init {
                    custom[FlashOpticalIlluminationPort.PORT_NAME] = flashBus
                    if (shutter != null) custom[ShutterPort.PORT_NAME] = shutter
                    if (lens != null) custom["lens"] = lens
                }

                override fun <T : Any> register(owner: String, name: String, type: Class<T>, port: T) {
                    custom[name] = port
                    if (type == SensorPort::class.java) sensor = port as SensorPort
                }

                @Suppress("UNCHECKED_CAST")
                override fun <T : Any> find(name: String, type: Class<T>): T? = custom[name] as? T

                override fun removeOwner(owner: String) = Unit
            }
            override val events = object : EventChannel {
                override fun publish(event: ComponentEvent) = Unit
                override fun subscribe(listener: (ComponentEvent) -> Unit): AutoCloseable = AutoCloseable {}
            }
            override fun dataPath(relative: String): Path = dir.resolve(relative)
        }

        fun createCmos(sourceFile: String = "scene://depth-studio"): SensorPort {
            component = CmosFactory().create(
                context,
                mapOf("sourceKind" to "optical-scene", "sourceFile" to sourceFile, "loop" to true),
            )
            component.start()
            return sensor
        }

        fun close() {
            if (::component.isInitialized) component.close()
        }
    }

    private fun withTempDir(block: (Path) -> Unit) {
        val dir = Files.createTempDirectory("cmos-flash-optics-test-")
        try {
            block(dir)
        } finally {
            Files.walk(dir).sorted(Comparator.reverseOrder()).forEach { Files.deleteIfExists(it) }
        }
    }

    private fun exposeToShorts(sensor: SensorPort, exposure: Exposure, still: Boolean = false): IntArray {
        val buf = ByteBuffer.allocate(1024 * 576 * 2).order(ByteOrder.LITTLE_ENDIAN)
        val written = if (still) sensor.exposeStill(exposure, buf) else sensor.expose(exposure, buf)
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

    private fun depthFilteredMeanDelta(
        lit: IntArray,
        ambient: IntArray,
        depthMeters: FloatArray,
        minDepthM: Float,
        maxDepthM: Float,
    ): Double {
        var sum = 0.0
        var count = 0
        for (i in lit.indices) {
            val d = depthMeters[i]
            if (d in minDepthM..maxDepthM) {
                sum += (lit[i] - ambient[i]).toDouble()
                count++
            }
        }
        require(count > 100) { "Too few pixels ($count) in depth range [$minDepthM, $maxDepthM]" }
        return sum / count
    }

    @Test
    fun `test 1 monotonic flash power scaling and misfire invariance with immutable base scene`() = withTempDir { dir ->
        val baseSource = ProceduralOpticsSceneSourceProvider().open(
            SceneSourceRequest("optical-scene", "scene://depth-studio", true) { dir.resolve(it) },
        ) as SceneSource3D
        val baseFrame = baseSource.renderForPose(CameraPose3D.IDENTITY)
        val baseSnapshotRed = baseFrame.red.copyOf()
        val lensSpy = SpyOpticalLens(
            currentParams = LensParameters("GF45", 45.0, 5.6, 2.5, 0.9, 0.0),
            ambientFrameProvider = { baseFrame },
        )
        val h = Harness(dir, lens = lensSpy)
        try {
            val cmos = h.createCmos("scene://depth-studio")

            val lens = lensSpy.parameters()
            // 1/125 s X-sync exposure (durationNanos = 2000 -> 8000 us)
            h.currentTick = 100_000L
            val offSamples = exposeToShorts(cmos, Exposure(h.currentTick, 2_000L, 100, lens))
            val offMean = regionMean(offSamples, 30, 340, 230, 520)

            // Misfired flash must leave image identical to ambient baseline
            h.currentTick = 1_000_000L
            h.flashBus.emit(nominalTick = h.currentTick + 4_000L * 54L, powerRatio = 1.0, misfired = true)
            val misfireSamples = exposeToShorts(cmos, Exposure(h.currentTick, 2_000L, 100, lens))
            val misfireMean = regionMean(misfireSamples, 30, 340, 230, 520)
            assertEquals(offMean, misfireMean, 1e-6, "Misfire must emit zero optical radiance")

            // 1/128 < 1/16 < 1/1 monotonic brightening + GPU 3D bypass verification
            lensSpy.gpu3dBayerCalls = 0
            lensSpy.radianceBayerCalls = 0

            h.currentTick = 2_000_000L
            h.flashBus.emit(nominalTick = h.currentTick + 4_000L * 54L, durationUs = 59.0, powerRatio = 1.0 / 128.0)
            val p128 = exposeToShorts(cmos, Exposure(h.currentTick, 2_000L, 100, lens))
            val p128Mean = regionMean(p128, 30, 340, 230, 520)

            h.currentTick = 4_000_000L
            h.flashBus.emit(nominalTick = h.currentTick + 4_000L * 54L, durationUs = 194.0, powerRatio = 1.0 / 16.0)
            val p16 = exposeToShorts(cmos, Exposure(h.currentTick, 2_000L, 100, lens))
            val p16Mean = regionMean(p16, 30, 340, 230, 520)

            h.currentTick = 6_000_000L
            h.flashBus.emit(nominalTick = h.currentTick + 4_000L * 54L, durationUs = 2_404.0, powerRatio = 1.0)
            val p1 = exposeToShorts(cmos, Exposure(h.currentTick, 2_000L, 100, lens))
            val p1Mean = regionMean(p1, 30, 340, 230, 520)

            assertEquals(0, lensSpy.gpu3dBayerCalls, "Active flash must bypass tryFilterGpuScene3dToBayer")
            assertEquals(3, lensSpy.radianceBayerCalls, "Active flash must route through filterRadianceFrame")
            assertTrue(p128Mean > offMean + 50.0, "1/128 ($p128Mean) must brighten foreground over OFF ($offMean)")
            assertTrue(p16Mean > p128Mean + 500.0, "1/16 ($p16Mean) must brighten > 1/128 ($p128Mean)")
            assertTrue(p1Mean > p16Mean + 5_000.0, "1/1 ($p1Mean) must brighten > 1/16 ($p16Mean)")
            println("TEST1_METRICS off=$offMean misfire=$misfireMean p128=$p128Mean p16=$p16Mean p1=$p1Mean")

            // Ensure base LinearRadianceFrame from source was never mutated
            assertTrue(baseSnapshotRed.contentEquals(lensSpy.lastRadianceFrame!!.red).not())
            val verifyCleanSource = ProceduralOpticsSceneSourceProvider().open(
                SceneSourceRequest("optical-scene", "scene://depth-studio", true, h.context::dataPath),
            ) as SceneSource3D
            assertContentEquals(baseSnapshotRed, verifyCleanSource.renderForPose(CameraPose3D.IDENTITY).red)
            verifyCleanSource.close()
        } finally {
            baseSource.close()
            h.close()
        }
    }

    @Test
    fun `test 2 true inverse-square 3D depth falloff on depth-studio and qr-ball`() = withTempDir { dir ->
        val lens = LensParameters("GF45", 45.0, 8.0, 2.5, 0.9, 0.0)

        // A. depth-studio: 0.8m foreground vs 2.5m midground vs 12.0m background
        val h1 = Harness(dir)
        try {
            val cmos = h1.createCmos("scene://depth-studio")
            val src = ProceduralOpticsSceneSourceProvider().open(
                SceneSourceRequest("optical-scene", "scene://depth-studio", true, h1.context::dataPath),
            ) as SceneSource3D
            val depths = checkNotNull(src.renderForPose(CameraPose3D.IDENTITY).depthMeters)
            src.close()

            h1.currentTick = 100_000L
            val ambient = exposeToShorts(cmos, Exposure(h1.currentTick, 2_000L, 100, lens))

            h1.currentTick = 2_000_000L
            h1.flashBus.emit(nominalTick = h1.currentTick + 4_000L * 54L, powerRatio = 1.0, zoomMm = 45)
            val flashed = exposeToShorts(cmos, Exposure(h1.currentTick, 2_000L, 100, lens))

            val fgDelta = depthFilteredMeanDelta(flashed, ambient, depths, 0.7f, 0.9f)
            val midDelta = depthFilteredMeanDelta(flashed, ambient, depths, 2.3f, 2.7f)
            val bgDelta = depthFilteredMeanDelta(flashed, ambient, depths, 11.5f, 12.5f)
            assertTrue(fgDelta > midDelta * 5.0, "0.8m delta ($fgDelta) must strongly exceed 2.5m delta ($midDelta)")
            assertTrue(fgDelta > bgDelta * 30.0, "0.8m delta ($fgDelta) must vastly exceed 12.0m delta ($bgDelta)")
            println("TEST2_DEPTH_STUDIO fg08m=$fgDelta mid25m=$midDelta bg12m=$bgDelta")
        } finally {
            h1.close()
        }

        // B. qr-ball: ~0.83..1.05m sphere vs 5.5m distant wall
        val h2 = Harness(dir)
        try {
            val cmos = h2.createCmos("scene://qr-ball?motion=off")
            val src = ProceduralOpticsSceneSourceProvider().open(
                SceneSourceRequest("optical-scene", "scene://qr-ball?motion=off", true, h2.context::dataPath),
            ) as SceneSource3D
            val depths = checkNotNull(src.renderForPose(CameraPose3D.IDENTITY).depthMeters)
            src.close()

            h2.currentTick = 100_000L
            val ambient = exposeToShorts(cmos, Exposure(h2.currentTick, 2_000L, 100, lens))

            h2.currentTick = 2_000_000L
            h2.flashBus.emit(nominalTick = h2.currentTick + 4_000L * 54L, powerRatio = 1.0, zoomMm = 45)
            val flashed = exposeToShorts(cmos, Exposure(h2.currentTick, 2_000L, 100, lens))

            val sphereDelta = depthFilteredMeanDelta(flashed, ambient, depths, 0.80f, 1.15f)
            val wallDelta = depthFilteredMeanDelta(flashed, ambient, depths, 5.20f, 5.70f)
            assertTrue(sphereDelta > wallDelta * 12.0, "qr-ball sphere delta ($sphereDelta) >> wall delta ($wallDelta)")
            println("TEST2_QR_BALL sphere=$sphereDelta wall55m=$wallDelta")
        } finally {
            h2.close()
        }
    }

    @Test
    fun `test 3 zoom beam cone concentration and bounce head softening`() = withTempDir { dir ->
        val wideLens = LensParameters("GF23", 24.0, 5.6, 2.5, 0.9, 0.0)
        val h = Harness(dir)
        try {
            val cmos = h.createCmos("scene://qr-ball?motion=off")
            h.currentTick = 100_000L
            val ambient = exposeToShorts(cmos, Exposure(h.currentTick, 2_000L, 100, wideLens))

            // 105mm telephoto flash zoom: concentrated brighter center, steep edge falloff
            h.currentTick = 2_000_000L
            h.flashBus.emit(nominalTick = h.currentTick + 4_000L * 54L, powerRatio = 1.0, zoomMm = 105, headPitchDeg = 0.0)
            val z105 = exposeToShorts(cmos, Exposure(h.currentTick, 2_000L, 100, wideLens))

            // 24mm wide flash zoom: lower center peak, broader edge illumination
            h.currentTick = 4_000_000L
            h.flashBus.emit(nominalTick = h.currentTick + 4_000L * 54L, powerRatio = 1.0, zoomMm = 24, headPitchDeg = 0.0)
            val z24 = exposeToShorts(cmos, Exposure(h.currentTick, 2_000L, 100, wideLens))

            val centerDelta105 = regionMean(z105, 480, 260, 544, 316) - regionMean(ambient, 480, 260, 544, 316)
            val centerDelta24 = regionMean(z24, 480, 260, 544, 316) - regionMean(ambient, 480, 260, 544, 316)
            val edgeDelta105 = regionMean(z105, 920, 240, 1000, 340) - regionMean(ambient, 920, 240, 1000, 340)
            val edgeDelta24 = regionMean(z24, 920, 240, 1000, 340) - regionMean(ambient, 920, 240, 1000, 340)

            assertTrue(centerDelta105 > centerDelta24 * 2.5, "105mm center ($centerDelta105) must concentrate > 24mm ($centerDelta24)")
            assertTrue(edgeDelta24 > edgeDelta105 * 2.0, "24mm edge ($edgeDelta24) must illuminate wider than 105mm ($edgeDelta105)")

            // Bounce head (75 deg) vs Direct (0 deg) on depth-studio foreground (0.8m) & midground (2.5m)
            val stdLens = LensParameters("GF45", 45.0, 8.0, 2.5, 0.9, 0.0)
            h.component.applySettings(mapOf("sourceKind" to "optical-scene", "sourceFile" to "scene://depth-studio", "loop" to true))
            val src = ProceduralOpticsSceneSourceProvider().open(
                SceneSourceRequest("optical-scene", "scene://depth-studio", true, h.context::dataPath),
            ) as SceneSource3D
            val depths = checkNotNull(src.renderForPose(CameraPose3D.IDENTITY).depthMeters)
            src.close()

            h.currentTick = 6_000_000L
            val dsAmbient = exposeToShorts(cmos, Exposure(h.currentTick, 2_000L, 100, stdLens))

            h.currentTick = 8_000_000L
            h.flashBus.emit(nominalTick = h.currentTick + 4_000L * 54L, powerRatio = 1.0, zoomMm = 45, headPitchDeg = 0.0)
            val direct = exposeToShorts(cmos, Exposure(h.currentTick, 2_000L, 100, stdLens))

            h.currentTick = 10_000_000L
            h.flashBus.emit(nominalTick = h.currentTick + 4_000L * 54L, powerRatio = 1.0, zoomMm = 45, headPitchDeg = 75.0)
            val bounced = exposeToShorts(cmos, Exposure(h.currentTick, 2_000L, 100, stdLens))

            val directFgDelta = depthFilteredMeanDelta(direct, dsAmbient, depths, 0.7f, 0.9f)
            val bounceFgDelta = depthFilteredMeanDelta(bounced, dsAmbient, depths, 0.7f, 0.9f)
            val directMidDelta = depthFilteredMeanDelta(direct, dsAmbient, depths, 2.3f, 2.7f)
            val bounceMidDelta = depthFilteredMeanDelta(bounced, dsAmbient, depths, 2.3f, 2.7f)

            assertTrue(bounceFgDelta > 50.0, "75 deg bounce must still visibly illuminate scene (fgDelta=$bounceFgDelta)")
            assertTrue(directFgDelta > bounceFgDelta * 4.0, "Direct 0 deg ($directFgDelta) must be much harsher than 75 deg bounce ($bounceFgDelta)")
            val directRatio = directFgDelta / directMidDelta.coerceAtLeast(1e-3)
            val bounceRatio = bounceFgDelta / bounceMidDelta.coerceAtLeast(1e-3)
            assertTrue(bounceRatio < directRatio * 0.5, "Bounce near/mid ratio ($bounceRatio) must be softer/smoother than direct ($directRatio)")
            println("TEST3_ZOOM_BOUNCE c105=$centerDelta105 c24=$centerDelta24 e105=$edgeDelta105 e24=$edgeDelta24 dirFg=$directFgDelta bncFg=$bounceFgDelta dirRatio=$directRatio bncRatio=$bounceRatio")
        } finally {
            h.close()
        }
    }

    @Test
    fun `test 4 shutter curtain shadow banding on fast non-HSS or sync offset and HSS uniformity`() = withTempDir { dir ->
        val shutter = TestShutterPort(enabled = true, curtainTravelUs = 4_000L)
        val h = Harness(dir, shutter = shutter)
        try {
            val cmos = h.createCmos("scene://qr-ball?motion=off")
            val lens = LensParameters("GF45", 45.0, 4.0, 2.5, 0.9, 0.0)

            // Baseline ambient at 1/1000 s (durationNanos = 250 -> 1000 us)
            h.currentTick = 100_000L
            val ambFast = exposeToShorts(cmos, Exposure(h.currentTick, 250L, 100, lens), still = true)

            // 4A: 1/1000 s non-HSS via ShutterPort + delayed StillReadoutLatch capture (+21M ticks!) on qr-ball
            val tOpenFast = 1_000_000L
            val tFrontOpenFast = tOpenFast + 4_000L * 54L
            shutter.fireXSync(tOpenFast, ShutterXSyncCurtain.FRONT_CURTAIN_START, ShutterMode.MECHANICAL)
            shutter.fireXSync(tFrontOpenFast, ShutterXSyncCurtain.FRONT_CURTAIN_OPEN, ShutterMode.MECHANICAL)
            h.flashBus.emit(nominalTick = tFrontOpenFast, durationUs = 2_400.0, powerRatio = 1.0, syncMode = FlashSyncMode.FRONT_CURTAIN)
            shutter.fireXSync(tOpenFast + 1_000L * 54L, ShutterXSyncCurtain.REAR_CURTAIN_START, ShutterMode.MECHANICAL)
            val readoutTickFast = tOpenFast + 21_000_000L
            h.currentTick = readoutTickFast
            val fastNonHss = exposeToShorts(cmos, Exposure(readoutTickFast, 250L, 100, lens), still = true)

            val topOccMean = regionMean(fastNonHss, 100, 30, 924, 240)
            val topAmbMean = regionMean(ambFast, 100, 30, 924, 240)
            val botLitDelta = regionMean(fastNonHss, 100, 440, 924, 560) - regionMean(ambFast, 100, 440, 924, 560)
            assertEquals(topAmbMean, topOccMean, 1e-3, "Top occluded rows must receive zero flash in 1/1000s non-HSS")
            assertTrue(
                botLitDelta > 1_000.0,
                "1/1000s non-HSS bottom open band must receive strong flash delta (botLitDelta=$botLitDelta)",
            )

            // 4B: Out-of-sync offset (-3200 us) at 1/125 s (exposure = 8000 us): top lit, bottom occluded
            val amb125 = exposeToShorts(cmos, Exposure(150_000L, 2_000L, 100, lens), still = true)
            val tOpenSync = 30_000_000L
            val tFrontOpenSync = tOpenSync + 4_000L * 54L
            shutter.fireXSync(tOpenSync, ShutterXSyncCurtain.FRONT_CURTAIN_START, ShutterMode.MECHANICAL)
            shutter.fireXSync(tFrontOpenSync, ShutterXSyncCurtain.FRONT_CURTAIN_OPEN, ShutterMode.MECHANICAL)
            h.flashBus.emit(
                nominalTick = tFrontOpenSync,
                syncOffsetUs = -3_200.0,
                durationUs = 1_200.0,
                powerRatio = 1.0,
                syncMode = FlashSyncMode.FRONT_CURTAIN,
            )
            val readoutSyncJitter = tOpenSync + 21_000_000L
            h.currentTick = readoutSyncJitter
            val earlyJitter = exposeToShorts(cmos, Exposure(readoutSyncJitter, 2_000L, 100, lens), still = true)
            val earlyTopDelta = regionMean(earlyJitter, 100, 40, 924, 200) - regionMean(amb125, 100, 40, 924, 200)
            val earlyBotDelta = regionMean(earlyJitter, 100, 400, 924, 560) - regionMean(amb125, 100, 400, 924, 560)
            assertEquals(0.0, earlyBotDelta, 1e-3, "Bottom occluded rows must receive zero flash on -3200us early sync")
            assertTrue(earlyTopDelta > 200.0, "Early sync offset must illuminate top band (delta=$earlyTopDelta)")

            // 4C: 1/1000 s HSS/FP mode (40 kHz flat-top pulse train spanning curtain travel + exposure) eliminates band!
            val tOpenHss = 60_000_000L
            shutter.fireXSync(tOpenHss, ShutterXSyncCurtain.FRONT_CURTAIN_START, ShutterMode.MECHANICAL)
            h.flashBus.emit(
                kind = FlashBurstKind.HSS_FP_TRAIN,
                syncMode = FlashSyncMode.HSS_FP,
                nominalTick = tOpenHss,
                durationUs = 5_000.0,
                powerRatio = 1.0,
            )
            val readoutHss = tOpenHss + 21_000_000L
            h.currentTick = readoutHss
            val hssSamples = exposeToShorts(cmos, Exposure(readoutHss, 250L, 100, lens), still = true)
            // Compare top vs bottom delta on the flat 5.5m right wall strip (x in 760..980) for exact uniformity check
            val hssTopDelta = regionMean(hssSamples, 760, 40, 980, 200) - regionMean(ambFast, 760, 40, 980, 200)
            val hssBotDelta = regionMean(hssSamples, 760, 380, 980, 540) - regionMean(ambFast, 760, 380, 980, 540)
            assertTrue(hssTopDelta > 5.0 && hssBotDelta > 5.0, "HSS must brighten both top ($hssTopDelta) and bottom ($hssBotDelta)")
            val hssRatio = hssTopDelta / hssBotDelta
            assertTrue(hssRatio in 0.90..1.10, "HSS must eliminate curtain shadow banding uniformly (ratio=$hssRatio)")

            // 4D: Direct uniform-gray 16:9 raw half-to-half check for 1/1000s non-HSS (> 2.0x), early jitter (> 2.0x), vs HSS (top ~= bottom)
            val grayPng = dir.resolve("uniform-gray.png")
            writeSolidPng(grayPng, 64, 36, 48, 48, 48)
            h.component.applySettings(mapOf("sourceKind" to "PNG", "sourceFile" to "uniform-gray.png", "loop" to true))
            val grayLens = LensParameters("GF45", 45.0, 5.6, 1.0, 0.9, 0.0)

            val tGrayFast = 90_000_000L
            shutter.fireXSync(tGrayFast, ShutterXSyncCurtain.FRONT_CURTAIN_START, ShutterMode.MECHANICAL)
            shutter.fireXSync(tGrayFast + 4_000L * 54L, ShutterXSyncCurtain.FRONT_CURTAIN_OPEN, ShutterMode.MECHANICAL)
            h.flashBus.emit(nominalTick = tGrayFast + 4_000L * 54L, durationUs = 2_400.0, powerRatio = 1.0)
            h.currentTick = tGrayFast + 21_000_000L
            val grayFastNonHss = exposeToShorts(cmos, Exposure(h.currentTick, 250L, 100, grayLens), still = true)
            val grayTopHalf = regionMean(grayFastNonHss, 0, 0, 1024, 288)
            val grayBotHalf = regionMean(grayFastNonHss, 0, 288, 1024, 576)
            assertTrue(
                grayBotHalf / grayTopHalf > 2.0,
                "Uniform 1/1000s non-HSS lit half ($grayBotHalf) / occluded half ($grayTopHalf) must be > 2.0",
            )

            val tGrayJitter = 105_000_000L
            shutter.fireXSync(tGrayJitter, ShutterXSyncCurtain.FRONT_CURTAIN_START, ShutterMode.MECHANICAL)
            shutter.fireXSync(tGrayJitter + 4_000L * 54L, ShutterXSyncCurtain.FRONT_CURTAIN_OPEN, ShutterMode.MECHANICAL)
            h.flashBus.emit(
                nominalTick = tGrayJitter + 4_000L * 54L,
                syncOffsetUs = -3_200.0,
                durationUs = 1_200.0,
                powerRatio = 1.0,
            )
            h.currentTick = tGrayJitter + 21_000_000L
            val grayEarlyJitter = exposeToShorts(cmos, Exposure(h.currentTick, 2_000L, 100, grayLens), still = true)
            val jitterTopHalf = regionMean(grayEarlyJitter, 0, 0, 1024, 288)
            val jitterBotHalf = regionMean(grayEarlyJitter, 0, 288, 1024, 576)
            assertTrue(
                jitterTopHalf / jitterBotHalf > 2.0,
                "Uniform -3200us sync offset lit top ($jitterTopHalf) / occluded bottom ($jitterBotHalf) must be > 2.0",
            )

            val tGrayHss = 120_000_000L
            shutter.fireXSync(tGrayHss, ShutterXSyncCurtain.FRONT_CURTAIN_START, ShutterMode.MECHANICAL)
            h.flashBus.emit(
                kind = FlashBurstKind.HSS_FP_TRAIN,
                syncMode = FlashSyncMode.HSS_FP,
                nominalTick = tGrayHss,
                durationUs = 5_000.0,
                powerRatio = 1.0,
            )
            h.currentTick = tGrayHss + 21_000_000L
            val grayHss = exposeToShorts(cmos, Exposure(h.currentTick, 250L, 100, grayLens), still = true)
            val grayHssTop = regionMean(grayHss, 0, 0, 1024, 288)
            val grayHssBot = regionMean(grayHss, 0, 288, 1024, 576)
            val grayHssRatio = grayHssTop / grayHssBot
            assertTrue(grayHssRatio in 0.95..1.05, "HSS top ($grayHssTop) ~= bottom ($grayHssBot), ratio=$grayHssRatio")

            println(
                "TEST4_CURTAIN qrBotLitDelta=$botLitDelta earlyTopDelta=$earlyTopDelta earlyBotDelta=$earlyBotDelta " +
                    "qrHssRatio=$hssRatio grayFastRatio=${grayBotHalf / grayTopHalf} " +
                    "grayJitterRatio=${jitterTopHalf / jitterBotHalf} " +
                    "grayHssTop=$grayHssTop grayHssBot=$grayHssBot grayHssRatio=$grayHssRatio",
            )
        } finally {
            h.close()
        }
    }

    @Test
    fun `test 5 ttl pre-flash brightens liveview and fused isp metering frame while misfire stays ambient`() = withTempDir { dir ->
        val baseSource = ProceduralOpticsSceneSourceProvider().open(
            SceneSourceRequest("optical-scene", "scene://depth-studio", true) { dir.resolve(it) },
        ) as SceneSource3D
        val baseFrame = baseSource.renderForPose(CameraPose3D.IDENTITY)
        val lensSpy = SpyOpticalLens(
            currentParams = LensParameters("GF45", 45.0, 2.8, 2.5, 0.9, 0.0),
            ambientFrameProvider = { baseFrame },
        )
        val h = Harness(dir, lens = lensSpy)
        try {
            val cmos = h.createCmos("scene://depth-studio")
            val lens = lensSpy.parameters()

            // Ambient LiveView metering baseline (Bayer + Fused ISP YUV)
            h.currentTick = 100_000L
            val ambExp = Exposure(h.currentTick, 1_000L, 100, lens)
            val ambKey = cmos.fusedFrameStateKey(ambExp)
            val ambBayer = exposeToShorts(cmos, ambExp)
            val ambMean = regionMean(ambBayer, 30, 340, 230, 520)

            val yuvSize = 1024 * 576 * 2
            val ambYuv = ByteArray(yuvSize)
            assertTrue(
                cmos.tryExposeFusedIspYuv(
                    LiveViewIspFusionRequest(ambExp, 1024, 576, 2048, LiveViewIspFusionRequest.FMT_UYVY422, 0, 0, 0, 1024, 576, 1024, 1024, 1024, 10),
                    ambYuv,
                    null,
                ),
            )
            val ambLuma = meanUyvyLumaFg(ambYuv)

            // Pre-flash misfire leaves LiveView metering frame at ambient baseline
            h.currentTick = 1_000_000L
            h.flashBus.emit(kind = FlashBurstKind.PRE_FLASH, nominalTick = h.currentTick, durationUs = 115.0, powerRatio = 1.0 / 32.0, misfired = true)
            val misExp = Exposure(h.currentTick, 1_000L, 100, lens)
            val misBayer = exposeToShorts(cmos, misExp)
            assertEquals(ambMean, regionMean(misBayer, 30, 340, 230, 520), 1e-6)

            // Valid TTL pre-flash brightens both LiveView Bayer and Fused ISP YUV metering frame
            h.currentTick = 3_000_000L
            h.flashBus.emit(kind = FlashBurstKind.PRE_FLASH, nominalTick = h.currentTick, durationUs = 115.0, powerRatio = 1.0 / 32.0, misfired = false)
            h.currentTick += 50_000L // ~0.9ms later, inside LiveView frame integration window
            val preExp = Exposure(h.currentTick, 1_000L, 100, lens)
            val preKey = cmos.fusedFrameStateKey(preExp)
            assertNotEquals(ambKey, preKey, "fusedFrameStateKey must invalidate when TTL pre-flash overlaps")

            val preBuf = ByteBuffer.allocate(yuvSize).order(ByteOrder.LITTLE_ENDIAN)
            val genBefore = cmos.currentFrameGeneration()
            val preBytes = cmos.exposeIfChanged(preExp, genBefore, preBuf)
            assertEquals(yuvSize, preBytes, "exposeIfChanged must not return EXPOSE_UNCHANGED during pre-flash")
            preBuf.flip()
            val preBayer = IntArray(1024 * 576) { preBuf.short.toInt() and 0xFFFF }
            val preMean = regionMean(preBayer, 30, 340, 230, 520)
            assertTrue(preMean > ambMean + 500.0, "TTL pre-flash ($preMean) must visibly brighten LiveView frame over ambient ($ambMean)")

            lensSpy.gpu3dIspCalls = 0
            lensSpy.radianceIspCalls = 0
            val preYuv = ByteArray(yuvSize)
            assertTrue(
                cmos.tryExposeFusedIspYuv(
                    LiveViewIspFusionRequest(preExp, 1024, 576, 2048, LiveViewIspFusionRequest.FMT_UYVY422, 0, 0, 0, 1024, 576, 1024, 1024, 1024, 10),
                    preYuv,
                    null,
                ),
            )
            assertEquals(0, lensSpy.gpu3dIspCalls, "Active flash must bypass tryFilterGpuScene3dToIspYuv")
            assertEquals(1, lensSpy.radianceIspCalls, "Active flash must route fused YUV through tryFilterRadianceToIspYuv")
            val preLuma = meanUyvyLumaFg(preYuv)
            assertTrue(preLuma > ambLuma + 2.0, "Fused ISP YUV luma ($preLuma) must exceed ambient ($ambLuma) during TTL pre-flash")
            println("TEST5_PREFLASH ambBayer=$ambMean preBayer=$preMean ambLuma=$ambLuma preLuma=$preLuma")

            // Advancing past the LiveView pre-flash window restores ambient metering cleanly
            h.currentTick += 2_000_000L
            val postExp = Exposure(h.currentTick, 1_000L, 100, lens)
            val postBayer = exposeToShorts(cmos, postExp)
            assertEquals(ambMean, regionMean(postBayer, 30, 340, 230, 520), 1e-6)
        } finally {
            baseSource.close()
            h.close()
        }
    }

    private fun writeSolidPng(path: Path, width: Int, height: Int, r: Int, g: Int, b: Int) {
        val img = java.awt.image.BufferedImage(width, height, java.awt.image.BufferedImage.TYPE_INT_RGB)
        val rgb = ((r and 0xFF) shl 16) or ((g and 0xFF) shl 8) or (b and 0xFF)
        for (y in 0 until height) {
            for (x in 0 until width) img.setRGB(x, y, rgb)
        }
        javax.imageio.ImageIO.write(img, "PNG", path.toFile())
    }

    private fun meanUyvyLumaFg(uyvy: ByteArray, x0: Int = 30, y0: Int = 340, x1: Int = 230, y1: Int = 520): Double {
        var sum = 0.0
        var count = 0
        for (y in y0 until y1) {
            val row = y * 2048
            for (x in x0 until x1) {
                sum += (uyvy[row + x * 2 + 1].toInt() and 0xFF)
                count++
            }
        }
        return if (count > 0) sum / count else 0.0
    }

    private companion object {
        fun xenon5600Rgb(): Triple<Double, Double, Double> {
            fun raw(k: Double, lam: Double) = 1.0 / (exp(1.438776877e-2 / (lam * k)) - 1.0)
            val r = raw(5600.0, 610e-9) / raw(6504.0, 610e-9)
            val g = raw(5600.0, 545e-9) / raw(6504.0, 545e-9)
            val b = raw(5600.0, 460e-9) / raw(6504.0, 460e-9)
            val s = 1.0 / (0.2126 * r + 0.7152 * g + 0.0722 * b)
            return Triple(r * s, g * s, b * s)
        }
    }
}
