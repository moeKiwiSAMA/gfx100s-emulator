package com.github.nyabanban.fuji.emulator.components.cmos

import com.github.nyabanban.fuji.emulator.api.*
import com.github.nyabanban.fuji.emulator.api.cmos.*
import java.nio.ByteOrder
import java.nio.file.Path

/**
 * Hardware component factory for the CMOS image sensor (`cmos`).
 *
 * Routes configured `sourceKind` values through [SceneSourceRegistry] so static image
 * formats (`JPEG`, `PNG`) produce cached linear RGGB Bayer radiance today while M-Optics
 * P1-P3 stream/capture providers (`VIDEO_FILE`, `RTMP_RTSP`, `WEBCAM`, `SHARED_TEXTURE`)
 * plug in cleanly without changing snapshot schemas or breaking existing callers.
 */
class CmosFactory(
    private val registry: SceneSourceRegistry,
) : ComponentFactory {
    constructor() : this(SceneSourceRegistry.defaultRegistry())

    override val descriptor = ComponentDescriptor(
        id = "cmos",
        version = "0.0.1",
        settings = listOf(
            Setting("sourceKind", ValueKind.TEXT, "JPEG", choices = registry.registeredKinds().toList()),
            Setting("sourceFile", ValueKind.TEXT, ""),
            Setting("loop", ValueKind.BOOLEAN, false),
            Setting("cmosDefectEnabled", ValueKind.BOOLEAN, false, description = "Enable simulated CMOS bad-pixel injection"),
            Setting("cmosDefectConfigPath", ValueKind.TEXT, "", description = "JSON config path for CMOS bad-pixel map (relative to cmos dir or absolute)"),
            Setting("cmosDefectSeed", ValueKind.INTEGER, 0L, description = "Deterministic PRNG seed for procedural CMOS bad-pixel generation"),
            Setting("cmosDefectHotCount", ValueKind.INTEGER, 0L, minimum = 0.0, maximum = 200000.0, description = "Procedural hot pixel count when cmosDefectConfigPath is empty"),
            Setting("cmosDefectDeadCount", ValueKind.INTEGER, 0L, minimum = 0.0, maximum = 200000.0, description = "Procedural dead pixel count when cmosDefectConfigPath is empty"),
            Setting("cmosDefectStuckCount", ValueKind.INTEGER, 0L, minimum = 0.0, maximum = 200000.0, description = "Procedural stuck pixel count when cmosDefectConfigPath is empty"),
            Setting("cmosDefectAvoidPdaf", ValueKind.BOOLEAN, true, description = "Avoid Sony IMX461 PDAF photosites during procedural generation"),
        ),
    )

    override fun create(context: ComponentContext, config: Map<String, Any>): HardwareComponent {
        val normalizedInitial = normalizeInitialConfig(descriptor.settings, config)
        return object : ScalarComponent("cmos", context, normalizedInitial), SensorPort, CmosDefectPort, LiveSensorReadout, CameraTimedSceneAudioProvider, StatefulComponent {
            @Volatile
            private var sceneSource: SceneSource? = null
            @Volatile
            private var latestScenePose3D: CameraPose3D = CameraPose3D.IDENTITY
            private var framesExposed: Long = 0L
            private var exhausted: Boolean = false
            private var asyncOpticsWorker: AsyncOpticsWorker? = null
            private var asyncFusedIspWorker: AsyncFusedIspWorker? = null
            @Volatile
            private var componentStarted: Boolean = false
            @Volatile
            private var sceneWarmupThread: Thread? = null
            private val frameGeneration = java.util.concurrent.atomic.AtomicLong(0L)
            private var lastExposeStateSig: Long = 0L
            private var hasExposedFrame: Boolean = false
            private var lastAsyncExposedGen: Long = -1L
            private var activeReadoutTick: Long? = null
            private var capturedExposure: Exposure? = null
            private var capturedImage: ReadoutImage? = null
            private var readoutBayer = CachedPackedBayerConverter()
            private val endReadout = AutoCloseable { activeReadoutTick = null }
            private val flashIlluminator = FlashOpticalIlluminator()
            private var trackedShutterPort: ShutterPort? = null
            private var shutterSyncSub: AutoCloseable? = null
            private val shutterTracker = FlashOpticalIlluminator.ShutterSyncTracker()
            @Volatile
            private var defectState: ResolvedDefectState = ResolvedDefectState.EMPTY
            @Volatile
            private var defectRevisionCounter: Long = 0L

            override val cmosDefectEnabled: Boolean
                get() = defectState.enabled

            override val cmosDefectRevision: Long
                get() = defectRevisionCounter

            override fun activeDefectModel(): CmosDefectModel? {
                val st = defectState
                return if (st.enabled) st.model?.takeIf { !it.isEmpty } else null
            }

            override fun activeDefectConfig(): CmosDefectConfig? = defectState.config

            override fun activeDefectConfigPath(): String = defectState.configPath

            override fun saveActiveDefectConfig(path: Path): Path {
                val resolved = if (path.isAbsolute) {
                    path.toAbsolutePath().normalize()
                } else {
                    context.dataPath(path.toString())
                }
                val cfg = defectState.config ?: CmosDefectConfig(
                    enabled = defectState.enabled,
                    seed = (values["cmosDefectSeed"] as? Number)?.toLong() ?: 0L,
                    avoidPdaf = (values["cmosDefectAvoidPdaf"] as? Boolean) ?: true,
                    defects = emptyList(),
                )
                CmosDefectConfigCodec.save(resolved, cfg.copy(enabled = defectState.enabled))
                return resolved
            }

            private fun resolveDefectPath(rawPath: String): Path {
                val trimmed = rawPath.trim()
                require(trimmed.isNotEmpty()) { "cmosDefectConfigPath is empty" }
                val parsed = Path.of(trimmed)
                return if (parsed.isAbsolute) {
                    parsed.toAbsolutePath().normalize()
                } else {
                    context.dataPath(trimmed)
                }
            }

            private fun resolveDefectState(settings: Map<String, Any>): ResolvedDefectState {
                val enabled = (settings["cmosDefectEnabled"] as? Boolean) ?: false
                val configPath = ((settings["cmosDefectConfigPath"] as? String).orEmpty()).trim()
                val seed = (settings["cmosDefectSeed"] as? Number)?.toLong() ?: 0L
                val hotCount = (settings["cmosDefectHotCount"] as? Number)?.toInt() ?: 0
                val deadCount = (settings["cmosDefectDeadCount"] as? Number)?.toInt() ?: 0
                val stuckCount = (settings["cmosDefectStuckCount"] as? Number)?.toInt() ?: 0
                val avoidPdaf = (settings["cmosDefectAvoidPdaf"] as? Boolean) ?: true
                require(hotCount >= 0 && deadCount >= 0 && stuckCount >= 0) {
                    "CMOS defect counts must be non-negative"
                }
                val totalProcedural = hotCount.toLong() + deadCount.toLong() + stuckCount.toLong()
                require(totalProcedural <= CmosDefectConfig.MAX_DEFECT_COUNT.toLong()) {
                    "Requested procedural CMOS defect count $totalProcedural exceeds ${CmosDefectConfig.MAX_DEFECT_COUNT}"
                }
                if (configPath == BANK14_STOCK_DPC_PROFILE) {
                    val seeded = buildBank14StockDpcConfig(
                        seed = if (seed != 0L) seed else BANK14_STOCK_DPC_DEFAULT_SEED,
                        enabled = enabled,
                        avoidPdaf = avoidPdaf,
                    )
                    return ResolvedDefectState(
                        enabled = enabled,
                        configPath = configPath,
                        config = seeded,
                        model = seeded.compile(),
                    )
                }
                if (configPath.isNotEmpty()) {
                    val filePath = resolveDefectPath(configPath)
                    val loaded = CmosDefectConfigCodec.load(filePath)
                    val compiled = loaded.compile()
                    return ResolvedDefectState(
                        enabled = enabled,
                        configPath = configPath,
                        config = loaded,
                        model = compiled,
                    )
                }
                if (totalProcedural > 0L) {
                    val generated = CmosDefectGenerator.generate(
                        CmosDefectGenerationParams(
                            seed = seed,
                            hotCount = hotCount,
                            deadCount = deadCount,
                            stuckCount = stuckCount,
                            avoidPdaf = avoidPdaf,
                        ),
                    )
                    return ResolvedDefectState(
                        enabled = enabled,
                        configPath = "",
                        config = generated,
                        model = generated.compile(),
                    )
                }
                return ResolvedDefectState(
                    enabled = enabled,
                    configPath = "",
                    config = null,
                    model = null,
                )
            }

            override fun beginLiveReadout(tick: Long): AutoCloseable {
                activeReadoutTick = tick
                return endReadout
            }

            private fun captureReadout(source: SceneSource, exposure: Exposure): ReadoutImage? {
                if (source !is PackedReadoutSource || activeReadoutTick != exposure.startTick) return null
                val previous = capturedImage
                if (previous != null && capturedExposure == exposure) return previous
                val packed = source.acquirePackedFrame() ?: return null
                val image = if (previous != null && previous.packed === packed) previous else {
                    ReadoutImage(packed, (source as? SceneSource2D)?.virtualSubjectDistanceM)
                }
                capturedImage = image
                capturedExposure = exposure
                return image
            }

            private fun clearReadout() {
                capturedExposure = null
                capturedImage = null
                readoutBayer = CachedPackedBayerConverter()
            }

            private val filterScratch = OpticalFilterScratch()
            private var filteredR = FloatArray(0)
            private var filteredG = FloatArray(0)
            private var filteredB = FloatArray(0)
            private var cachedSyncSpatialSrcRed: FloatArray? = null
            private var cachedSyncSpatialSrcSeq: Long = -1L
            private var cachedSyncSpatialFilterRev: Long = -1L
            private var cachedSyncSpatialFrame: LinearRadianceFrame? = null

            override val sceneAudioEnabled: Boolean
                get() = (sceneSource as? SceneAudioProvider)?.sceneAudioEnabled == true

            override val hasCameraTimedAudio: Boolean
                get() = sceneSource is MilkFrogSceneSource

            override fun sampleAudioAtTick(out: ShortArray, frames: Int, pose: CameraPose3D, tick: Long): Int {
                val source = sceneSource as? MilkFrogSceneSource ?: return 0
                return source.sampleAudioAtNanos(out, frames, if (pose.isIdentity) latestScenePose3D else pose, cameraNanos(tick))
            }

            override val sceneAudioName: String
                get() = (sceneSource as? SceneAudioProvider)?.sceneAudioName ?: "3D Scene Audio"

            override fun sampleAudioStereo48k(
                pcmStereoInterleaved: ShortArray,
                frames: Int,
                pose: CameraPose3D,
            ): Int {
                val active = sceneSource as? SceneAudioProvider
                if (active == null || !active.sceneAudioEnabled) {
                    if (frames > 0) pcmStereoInterleaved.fill(0, 0, frames * 2)
                    return frames.coerceAtLeast(0)
                }
                val effectivePose = if (pose.isIdentity) latestScenePose3D else pose
                return active.sampleAudioStereo48k(pcmStereoInterleaved, frames, effectivePose)
            }

            init {
                defectState = resolveDefectState(values)
                sceneSource = loadValidatedSource(values)
                context.ports.register(id, "cmos", SensorPort::class.java, this)
            }

            override fun currentFrameGeneration(): Long = frameGeneration.get()

            private fun recordExposeGeneration(stateSig: Long, alwaysBump: Boolean) {
                if (alwaysBump || !hasExposedFrame || stateSig != lastExposeStateSig) {
                    lastExposeStateSig = stateSig
                    hasExposedFrame = true
                    frameGeneration.incrementAndGet()
                }
            }

            private fun mix64(h: Long, v: Long): Long = (h xor v) * 0x9E3779B97F4A7C15UL.toLong()

            private fun computeSyncStateSig(
                source: SceneSource,
                sourceSeq: Long,
                poseKey: Long,
                exposure: Exposure,
                opticalFilter: OpticalSceneFilter?,
                filterStack: OpticalFilterStackPort?,
                ibis: IbisShiftPort?,
                flashStateSig: Long = 0L,
            ): Long {
                var h = 1125899906842597L
                h = mix64(h, System.identityHashCode(source).toLong())
                h = mix64(h, sourceSeq)
                h = mix64(h, poseKey)
                h = mix64(h, exposure.durationNanos)
                h = mix64(h, exposure.iso.toLong())
                h = mix64(h, exposure.lens.hashCode().toLong())
                h = mix64(h, if (opticalFilter?.enabled == true) 1L else 0L)
                h = mix64(h, opticalFilter?.opticalStateVersion() ?: 0L)
                if (filterStack != null) {
                    h = mix64(h, if (filterStack.enabled) 1L else 0L)
                    h = mix64(h, filterStack.revision)
                    h = mix64(h, filterStack.totalTransmittance().toRawBits())
                    h = mix64(h, if (filterStack.hasActiveSpatialEffects()) 1L else 0L)
                }
                if (ibis != null) {
                    h = mix64(h, ibis.ibisMode.toLong())
                    h = mix64(h, ibis.shiftXUm.toRawBits())
                    h = mix64(h, ibis.shiftYUm.toRawBits())
                    h = mix64(h, ibis.rollDeg.toRawBits())
                }
                if (flashStateSig != 0L) {
                    h = mix64(h, flashStateSig)
                }
                val st = defectState
                if (st.enabled) {
                    h = mix64(h, 0x444546454354534CL)
                    h = mix64(h, defectRevisionCounter)
                    h = mix64(h, st.model?.contentHash ?: 0L)
                }
                return h xor (h ushr 31)
            }

            private var lastFocusMotorBusyTick: Long = Long.MIN_VALUE

            private fun stopSceneWarmupThread() {
                sceneWarmupThread?.let { t ->
                    sceneWarmupThread = null
                    t.interrupt()
                    runCatching { t.join(500L) }
                }
            }

            private fun resetAsyncOpticsWorker() {
                stopSceneWarmupThread()
                clearReadout()
                asyncOpticsWorker?.close()
                asyncOpticsWorker = null
                asyncFusedIspWorker?.close()
                asyncFusedIspWorker = null
                cachedSyncSpatialSrcRed = null
                cachedSyncSpatialFrame = null
                lastFocusMotorBusyTick = Long.MIN_VALUE
            }

            private fun triggerAsyncBootWarmupOnOwner() {
                if (!context.relaxedMode || !(values["loop"] as Boolean) || exhausted) return
                val file = (values["sourceFile"] as? String).orEmpty()
                if (file.isEmpty()) return
                val source = sceneSource ?: return
                val supportsRadiance = source is SceneSource3D || source is SceneSource2D || source is LinearRgbFrameSource
                if (!supportsRadiance) return
                val opticalFilter = findOpticalFilter()
                val filterStack = findOpticalFilterStack()
                val ibis = findIbisShiftPort()
                val orientation = if (source is SceneSource3D) findOrientationPort() else null
                val lensParams = context.ports.find("mount", MountPort::class.java)?.attachedLens()
                    ?: context.ports.find("lens", LensPort::class.java)?.parameters()
                    ?: WARMUP_DEFAULT_LENS
                val initialPose = if (source is SceneSource3D) {
                    CameraPose3D.fromOrientationAndIbis(
                        orientation = orientation,
                        ibis = ibis,
                        tick = context.clock.ticks(),
                        focalLengthMm = lensParams.focalLengthMm,
                    ).also { latestScenePose3D = it }
                } else {
                    null
                }
                val warmupExposure = Exposure(
                    startTick = context.clock.ticks(),
                    durationNanos = WARMUP_DURATION_NANOS,
                    iso = WARMUP_ISO,
                    lens = lensParams,
                )
                if (opticalFilter != null && opticalFilter.enabled) {
                    val worker = asyncOpticsWorker ?: AsyncOpticsWorker(FRAME_BYTES).also { asyncOpticsWorker = it }
                    worker.submitWarmup(
                        source = source,
                        pose = initialPose,
                        opticalFilter = opticalFilter,
                        filterStack = filterStack,
                        exposure = warmupExposure,
                        geometry = SENSOR_GEOMETRY,
                    )
                } else {
                    stopSceneWarmupThread()
                    sceneWarmupThread = Thread(
                        {
                            runCatching { sampleRadianceFrame(source, initialPose) }
                        },
                        "fuji-cmos-scene-warmup",
                    ).apply {
                        isDaemon = true
                        start()
                    }
                }
            }

            override fun start() {
                componentStarted = true
                findShutterPortAndSync()
                triggerAsyncBootWarmupOnOwner()
            }

            private fun buildRequest(settings: Map<String, Any>): SceneSourceRequest {
                val kind = (settings["sourceKind"] ?: values["sourceKind"]) as? String ?: "JPEG"
                val file = ((settings["sourceFile"] ?: values["sourceFile"]) as? String).orEmpty()
                val loop = (settings["loop"] ?: values["loop"]) as? Boolean ?: false
                return SceneSourceRequest(
                    kind = kind,
                    sourceRef = file,
                    loop = loop,
                    resolveDataPath = context::dataPath,
                )
            }

            private fun loadValidatedSource(settings: Map<String, Any>, existing: SceneSource? = null): SceneSource? {
                val request = buildRequest(settings)
                val provider = registry.providerFor(request.kind)
                if (request.sourceRef.isEmpty()) return null
                return if (provider.capability == SceneSourceCapability.READY) {
                    if (
                        request.kind == StreamIngestSceneSource.KIND &&
                        existing is StreamIngestSceneSource
                    ) {
                        val nextEndpoint = StreamIngestSceneSource.parseAndValidateEndpoint(request.sourceRef)
                        if (nextEndpoint.port != 0 && nextEndpoint == existing.endpoint) {
                            return existing
                        }
                    }
                    if (provider is ProceduralOpticsSceneSourceProvider) {
                        provider.open(request) { cameraNanos(context.clock.ticks()) }
                    } else {
                        provider.open(request)
                    }
                } else {
                    provider.validate(request)
                    null
                }
            }

            private fun findOpticalFilter(): OpticalSceneFilter? =
                context.ports.find("lens", LensPort::class.java) as? OpticalSceneFilter

            private fun findOrientationPort(): CameraOrientationPort? =
                context.ports.find(CameraOrientationPort.MMA8452Q_PORT_NAME, CameraOrientationPort::class.java)
                    ?: context.ports.find("i2c-bus.orientation", CameraOrientationPort::class.java)

            private fun findIbisShiftPort(): IbisShiftPort? =
                context.ports.find(IbisShiftPort.PORT_NAME, IbisShiftPort::class.java)

            private fun findOpticalFilterStack(): OpticalFilterStackPort? =
                context.ports.find(OpticalFilterStackPort.PORT_NAME, OpticalFilterStackPort::class.java)

            private fun findFlashOpticsPort(): FlashOpticalIlluminationPort? =
                context.ports.find(FlashOpticalIlluminationPort.PORT_NAME, FlashOpticalIlluminationPort::class.java)

            private fun findShutterPortAndSync(): ShutterPort? {
                val port = context.ports.find(ShutterPort.PORT_NAME, ShutterPort::class.java)?.takeIf { it.enabled }
                if (port !== trackedShutterPort) {
                    shutterSyncSub?.close()
                    shutterSyncSub = null
                    trackedShutterPort = port
                    if (port != null) {
                        shutterSyncSub = port.addXSyncListener(shutterTracker::onXSync)
                    }
                }
                return port
            }

            private fun applySpatialFiltersSync(
                frame: LinearRadianceFrame,
                filterStack: OpticalFilterStackPort?,
                exposure: Exposure,
                frameIndex: Long,
                opticalFilter: OpticalSceneFilter? = null,
            ): LinearRadianceFrame {
                if (filterStack == null || !filterStack.hasActiveSpatialEffects()) return frame
                if (opticalFilter != null && opticalFilter.handlesSpatialFilterStack(filterStack)) return frame
                val filterRev = filterStack.revision
                val cached = cachedSyncSpatialFrame
                if (
                    cached != null &&
                    frame.sequence > 0L &&
                    cachedSyncSpatialSrcRed === frame.red &&
                    cachedSyncSpatialSrcSeq == frame.sequence &&
                    cachedSyncSpatialFilterRev == filterRev &&
                    cached.width == frame.width &&
                    cached.height == frame.height
                ) {
                    return cached
                }
                val count = frame.width * frame.height
                if (filteredR.size < count) {
                    filteredR = FloatArray(count)
                    filteredG = FloatArray(count)
                    filteredB = FloatArray(count)
                }
                System.arraycopy(frame.red, 0, filteredR, 0, count)
                System.arraycopy(frame.green, 0, filteredG, 0, count)
                System.arraycopy(frame.blue, 0, filteredB, 0, count)
                val filterCtx = OpticalFilterContext(
                    depthMeters = frame.depthMeters,
                    fNumber = exposure.lens.aperture,
                    focalLengthMm = exposure.lens.focalLengthMm,
                    focusDistanceM = exposure.lens.focusDistanceM,
                    rollDeg = frame.pose.rollDeg,
                    pitchDeg = frame.pose.pitchDeg,
                    frameIndex = frameIndex,
                )
                filterStack.applySpatialStack(filteredR, filteredG, filteredB, frame.width, frame.height, filterScratch, filterCtx)
                val outSeq = mixSpatialSequence(frame.sequence, filterRev)
                val outFrame = LinearRadianceFrame(
                    width = frame.width,
                    height = frame.height,
                    red = filteredR,
                    green = filteredG,
                    blue = filteredB,
                    depthMeters = frame.depthMeters,
                    dimension = frame.dimension,
                    virtualSubjectDistanceM = frame.virtualSubjectDistanceM,
                    pose = frame.pose,
                    sequence = outSeq,
                )
                cachedSyncSpatialSrcRed = frame.red
                cachedSyncSpatialSrcSeq = frame.sequence
                cachedSyncSpatialFilterRev = filterRev
                cachedSyncSpatialFrame = outFrame
                return outFrame
            }

            private fun exposureWithDirectFilterTransmittance(
                exposure: Exposure,
                filterStack: OpticalFilterStackPort?,
            ): Exposure {
                val trans = filterStack?.totalTransmittance() ?: 1.0
                if (trans >= 0.999999) return exposure
                return exposure.copy(
                    lens = exposure.lens.copy(
                        transmission = (exposure.lens.transmission * trans).coerceIn(1e-6, 1.0),
                    ),
                )
            }

            override fun validateSettings(settings: Map<String, Any>) {
                val merged = values + settings
                if (settings.keys.any { it in DEFECT_SETTING_KEYS }) {
                    resolveDefectState(merged)
                }
                val request = buildRequest(settings)
                val provider = registry.providerFor(request.kind)
                if (request.sourceRef.isEmpty()) return
                provider.validate(request)
            }

            override fun applySettings(settings: Map<String, Any>) {
                val nextValues = values + settings
                val defectTouched = settings.keys.any { it in DEFECT_SETTING_KEYS }
                val nextDefects = if (defectTouched) resolveDefectState(nextValues) else defectState
                val previous = sceneSource
                val nextSource = loadValidatedSource(nextValues, existing = previous)
                if (previous !== nextSource) {
                    resetAsyncOpticsWorker()
                    previous?.close()
                }
                sceneSource = nextSource
                if (defectTouched) {
                    defectState = nextDefects
                    defectRevisionCounter++
                }
                values = nextValues
                if (settings.keys.any { it in SOURCE_SETTING_KEYS } || previous !== nextSource) {
                    framesExposed = 0L
                    exhausted = false
                }
                hasExposedFrame = false
                lastAsyncExposedGen = -1L
                frameGeneration.incrementAndGet()
                if (componentStarted && previous !== nextSource) {
                    triggerAsyncBootWarmupOnOwner()
                }
            }

            override fun expose(exposure: Exposure, destination: java.nio.ByteBuffer): Int =
                exposeInternal(exposure, destination, allowAsync = (values["loop"] as Boolean))

            override fun exposeIfChanged(
                exposure: Exposure,
                cachedGeneration: Long,
                destination: java.nio.ByteBuffer,
            ): Int = exposeInternal(
                exposure = exposure,
                destination = destination,
                allowAsync = (values["loop"] as Boolean),
                cachedGeneration = cachedGeneration,
            )

            override fun exposeStill(exposure: Exposure, destination: java.nio.ByteBuffer): Int =
                exposeInternal(exposure, destination, allowAsync = false, isStillCapture = true)

            override fun supportsFusedIspStats(): Boolean {
                if (activeDefectModel() != null) return false
                val file = values["sourceFile"] as String
                if (file.isEmpty() || exhausted) return false
                val kind = values["sourceKind"] as String
                if (registry.providerFor(kind).capability != SceneSourceCapability.READY) return false
                if (sceneSource == null) return false
                val opticalFilter = findOpticalFilter() ?: return false
                if (!opticalFilter.enabled || !opticalFilter.supportsFusedIspStats()) return false
                val filterStack = findOpticalFilterStack()
                if (filterStack != null && filterStack.hasActiveSpatialEffects() && !opticalFilter.handlesSpatialFilterStack(filterStack)) {
                    return false
                }
                return true
            }

            override fun fusedFrameStateKey(exposure: Exposure): Long {
                val file = values["sourceFile"] as String
                if (file.isEmpty() || exhausted) return -1L
                val kind = values["sourceKind"] as String
                if (registry.providerFor(kind).capability != SceneSourceCapability.READY) return -1L
                val source = sceneSource ?: return -1L
                // A live producer can reuse its output only while the exact sampled generation is unchanged.
                val liveGeneration = if (source is LiveStreamSceneSource) {
                    if (activeReadoutTick == exposure.startTick && source is PackedReadoutSource) {
                        captureReadout(source, exposure)?.packed?.sequence ?: return -1L
                    } else {
                        source.fusedFrameSequence ?: return -1L
                    }
                } else null
                val opticalFilter = findOpticalFilter() ?: return -1L
                if (!opticalFilter.enabled) return -1L
                if (opticalFilter.opticalStateVersion() < 0L) return -1L
                val orientation = findOrientationPort()
                if (orientation?.accelEnabled == true && orientation.shakeAmpDeg > 0.0) return -1L
                val ibis = findIbisShiftPort()
                val filterStack = findOpticalFilterStack()
                val poseKey = if (source is SceneSource3D) {
                    CameraPose3D.fromOrientationAndIbis(
                        orientation = orientation,
                        ibis = ibis,
                        tick = context.clock.ticks(),
                        focalLengthMm = exposure.lens.focalLengthMm,
                    ).quantizedFullKey()
                } else {
                    0L
                }
                val flashPort = findFlashOpticsPort()
                val shutterPort = findShutterPortAndSync()
                val flashPlan = flashIlluminator.resolvePlan(
                    flashPort = flashPort,
                    shutterPort = shutterPort,
                    shutterSnap = if (shutterPort != null) shutterTracker.snapshot() else null,
                    exposure = exposure,
                    isStillCapture = false,
                )
                val flashStateSig = flashIlluminator.stateSignature(flashPort, flashPlan)
                val sourceSeq = liveGeneration ?: when (source) {
                    is SceneSource2D -> source.samplePlanarRadiance().sequence
                    is SceneSourceTelemetry -> source.framesReceived
                    else -> 1L
                }
                return computeSyncStateSig(
                    source = source,
                    sourceSeq = sourceSeq,
                    poseKey = poseKey,
                    exposure = exposure,
                    opticalFilter = opticalFilter,
                    filterStack = filterStack,
                    ibis = ibis,
                    flashStateSig = flashStateSig,
                ) and Long.MAX_VALUE
            }

            private fun tryExposeFusedIspYuvResolved(
                source: SceneSource,
                readout: ReadoutImage?,
                pose: CameraPose3D?,
                opticalFilter: OpticalSceneFilter,
                filterStack: OpticalFilterStackPort?,
                ibis: IbisShiftPort?,
                flashPlan: FlashOpticalIlluminator.FlashPlan,
                flashStateSig: Long,
                request: LiveViewIspFusionRequest,
                outYOrPacked: ByteArray,
                outUvPlane: ByteArray?,
                frameIndex: Long,
                recordExposure: Boolean,
            ): Boolean {
                if (!flashPlan.isActive && source is SceneSource3D && pose != null && opticalFilter.supportsGpuScene3d()) {
                    val gpuSpec = source.gpuScene3dRenderSpec(pose)
                    if (gpuSpec != null && opticalFilter.tryFilterGpuScene3dToIspYuv(
                            spec = gpuSpec,
                            geometry = SENSOR_GEOMETRY,
                            request = request,
                            outYOrPacked = outYOrPacked,
                            outUvPlane = outUvPlane,
                            frameIndex = frameIndex,
                        )
                    ) {
                        if (recordExposure) {
                            val sig = computeSyncStateSig(
                                source = source,
                                sourceSeq = gpuSpec.sequence,
                                poseKey = gpuSpec.pose.quantizedFullKey(),
                                exposure = request.exposure,
                                opticalFilter = opticalFilter,
                                filterStack = filterStack,
                                ibis = ibis,
                                flashStateSig = flashStateSig,
                            )
                            recordExposeGeneration(sig, alwaysBump = opticalFilter.opticalStateVersion() < 0L)
                            framesExposed++
                            if (!(values["loop"] as Boolean)) {
                                exhausted = true
                            }
                        }
                        return true
                    }
                }
                val baseFrame = readout?.radiance ?: sampleRadianceFrame(source, pose) ?: return false
                val frame = if (flashPlan.isActive) {
                    flashIlluminator.illuminate(baseFrame, request.exposure, flashPlan)
                } else {
                    baseFrame
                }
                val ok = opticalFilter.tryFilterRadianceToIspYuv(
                    frame = frame,
                    geometry = SENSOR_GEOMETRY,
                    request = request,
                    outYOrPacked = outYOrPacked,
                    outUvPlane = outUvPlane,
                    frameIndex = frameIndex,
                )
                if (!ok) return false
                if (recordExposure) {
                    val sig = computeSyncStateSig(
                        source = source,
                        sourceSeq = frame.sequence,
                        poseKey = frame.pose.quantizedFullKey(),
                        exposure = request.exposure,
                        opticalFilter = opticalFilter,
                        filterStack = filterStack,
                        ibis = ibis,
                        flashStateSig = flashStateSig,
                    )
                    recordExposeGeneration(sig, alwaysBump = opticalFilter.opticalStateVersion() < 0L)
                    framesExposed++
                    if (!(values["loop"] as Boolean)) {
                        exhausted = true
                    }
                }
                return true
            }

            override fun tryExposeFusedIspYuv(
                request: LiveViewIspFusionRequest,
                outYOrPacked: ByteArray,
                outUvPlane: ByteArray?,
            ): Boolean {
                if (activeDefectModel() != null) return false
                val file = values["sourceFile"] as String
                if (file.isEmpty() || exhausted) return false
                val kind = values["sourceKind"] as String
                val provider = registry.providerFor(kind)
                if (provider.capability != SceneSourceCapability.READY) return false
                val source = sceneSource ?: return false
                val opticalFilter = findOpticalFilter() ?: return false
                if (!opticalFilter.enabled) return false
                val filterStack = findOpticalFilterStack()
                if (filterStack != null && filterStack.hasActiveSpatialEffects() && !opticalFilter.handlesSpatialFilterStack(filterStack)) {
                    return false
                }
                val orientation = findOrientationPort()
                val ibis = findIbisShiftPort()
                val pose = if (source is SceneSource3D) {
                    CameraPose3D.fromOrientationAndIbis(
                        orientation = orientation,
                        ibis = ibis,
                        tick = context.clock.ticks(),
                        focalLengthMm = request.exposure.lens.focalLengthMm,
                    ).also { latestScenePose3D = it }
                } else {
                    null
                }
                val readout = captureReadout(source, request.exposure)
                val flashPort = findFlashOpticsPort()
                val shutterPort = findShutterPortAndSync()
                val flashPlan = flashIlluminator.resolvePlan(
                    flashPort = flashPort,
                    shutterPort = shutterPort,
                    shutterSnap = if (shutterPort != null) shutterTracker.snapshot() else null,
                    exposure = request.exposure,
                    isStillCapture = false,
                )
                val flashStateSig = flashIlluminator.stateSignature(flashPort, flashPlan)
                if (!flashPlan.isActive && request.asyncAllowed && (values["loop"] as Boolean) && componentStarted && context.relaxedMode) {
                    val worker = asyncFusedIspWorker ?: AsyncFusedIspWorker().also { asyncFusedIspWorker = it }
                    val curFrameIndex = framesExposed
                    val alwaysBump = opticalFilter.opticalStateVersion() < 0L
                    return worker.exposeDoubleBuffered(
                        source = source,
                        readout = readout,
                        pose = pose,
                        opticalFilter = opticalFilter,
                        filterStack = filterStack,
                        ibis = ibis,
                        request = request,
                        outYOrPacked = outYOrPacked,
                        outUvPlane = outUvPlane,
                        frameIndex = curFrameIndex,
                        renderFn = { jobReq, yDst, uvDst, jobReadout, jobPose, jobIdx ->
                            tryExposeFusedIspYuvResolved(
                                source = source,
                                readout = jobReadout,
                                pose = jobPose,
                                opticalFilter = opticalFilter,
                                filterStack = filterStack,
                                ibis = ibis,
                                flashPlan = FlashOpticalIlluminator.FlashPlan.NONE,
                                flashStateSig = flashStateSig,
                                request = jobReq,
                                outYOrPacked = yDst,
                                outUvPlane = uvDst,
                                frameIndex = jobIdx,
                                recordExposure = false,
                            )
                        },
                        onServed = { sig ->
                            recordExposeGeneration(sig, alwaysBump = alwaysBump)
                            framesExposed++
                        },
                    )
                }
                return tryExposeFusedIspYuvResolved(
                    source = source,
                    readout = readout,
                    pose = pose,
                    opticalFilter = opticalFilter,
                    filterStack = filterStack,
                    ibis = ibis,
                    flashPlan = flashPlan,
                    flashStateSig = flashStateSig,
                    request = request,
                    outYOrPacked = outYOrPacked,
                    outUvPlane = outUvPlane,
                    frameIndex = framesExposed,
                    recordExposure = true,
                )
            }

            private fun exposeInternal(
                exposure: Exposure,
                destination: java.nio.ByteBuffer,
                allowAsync: Boolean,
                cachedGeneration: Long = -1L,
                isStillCapture: Boolean = false,
            ): Int {
                StaticImageSceneSource.validateExposure(exposure)
                val file = values["sourceFile"] as String
                check(file.isNotEmpty()) { "CMOS sourceFile is not configured" }
                val kind = values["sourceKind"] as String
                val provider = registry.providerFor(kind)
                check(provider.capability == SceneSourceCapability.READY) {
                    "CMOS sourceKind $kind is ${provider.capability.name}: ${provider.pipelineStatus(kind)}"
                }
                if (exhausted) return 0
                val source = checkNotNull(sceneSource) { "CMOS $kind scene source not initialized" }
                val dstStartPos = destination.position()
                val opticalFilter = findOpticalFilter()
                val filterStack = findOpticalFilterStack()
                val ibis = findIbisShiftPort()
                val orientation = if (source is SceneSource3D) findOrientationPort() else null
                val pose = if (source is SceneSource3D) {
                    CameraPose3D.fromOrientationAndIbis(
                        orientation = orientation,
                        ibis = ibis,
                        tick = context.clock.ticks(),
                        focalLengthMm = exposure.lens.focalLengthMm,
                    ).also { latestScenePose3D = it }
                } else {
                    null
                }
                var asyncPublishedGen: Long = -1L
                var asyncCopySkipped = false
                var syncSourceSeq: Long = 0L
                val syncPoseKey: Long = pose?.quantizedFullKey() ?: 0L
                val readout = captureReadout(source, exposure)
                val supportsRadiance = source is SceneSource3D || source is SceneSource2D || source is LinearRgbFrameSource
                val flashPort = findFlashOpticsPort()
                val shutterPort = findShutterPortAndSync()
                val flashPlan = flashIlluminator.resolvePlan(
                    flashPort = flashPort,
                    shutterPort = shutterPort,
                    shutterSnap = if (shutterPort != null) shutterTracker.snapshot() else null,
                    exposure = exposure,
                    isStillCapture = isStillCapture,
                )
                val flashStateSig = flashIlluminator.stateSignature(flashPort, flashPlan)

                if (opticalFilter != null && opticalFilter.enabled && supportsRadiance) {
                    val relaxedLiveAsync = componentStarted && context.relaxedMode
                    val useAsync = allowAsync && !flashPlan.isActive && when {
                        source is SceneSource3D -> {
                            if (relaxedLiveAsync) {
                                true
                            } else {
                                val dynamicHandheldShake = orientation?.accelEnabled == true && orientation.shakeAmpDeg > 0.0
                                val dynamicAnimated3D = source is LiveStreamSceneSource && source.latestFrameSequence > 0L
                                val lensPort = context.ports.find("lens", LensPort::class.java)
                                val nowTick = context.clock.ticks()
                                val motorBusy = (lensPort as? ModularLensPort)?.focusMotorBusy == true
                                if (motorBusy) {
                                    lastFocusMotorBusyTick = nowTick
                                }
                                val recentFocusSweep = motorBusy ||
                                    (lastFocusMotorBusyTick != Long.MIN_VALUE && (nowTick - lastFocusMotorBusyTick) in 0L..10_800_000L)
                                dynamicHandheldShake || dynamicAnimated3D || recentFocusSweep
                            }
                        }
                        source is LiveStreamSceneSource -> source.latestFrameSequence > 0L
                        source is SceneSource2D -> true
                        else -> false
                    }
                    if (useAsync) {
                        val worker = asyncOpticsWorker ?: AsyncOpticsWorker(FRAME_BYTES).also { asyncOpticsWorker = it }
                        val skipCopyIfGen = if (
                            cachedGeneration >= 0L &&
                            hasExposedFrame &&
                            lastAsyncExposedGen > 0L &&
                            cachedGeneration == frameGeneration.get() &&
                            lastExposeStateSig == mix64(0x4153594E4347454EL, lastAsyncExposedGen)
                        ) {
                            lastAsyncExposedGen
                        } else {
                            -1L
                        }
                        val rawGen = worker.exposeDoubleBuffered(
                            source = source,
                            readout = readout,
                            pose = pose,
                            opticalFilter = opticalFilter,
                            filterStack = filterStack,
                            exposure = exposure,
                            geometry = SENSOR_GEOMETRY,
                            frameIndex = framesExposed,
                            destination = destination,
                            periodicRefresh = source is LiveStreamSceneSource && source !is SceneSource3D,
                            skipCopyIfAsyncGen = skipCopyIfGen,
                        )
                        if (rawGen < 0L) {
                            asyncCopySkipped = true
                            asyncPublishedGen = -rawGen
                        } else {
                            asyncPublishedGen = rawGen
                        }
                    } else {
                        val gpuSpec = if (!flashPlan.isActive && source is SceneSource3D && pose != null && opticalFilter.supportsGpuScene3d() &&
                            (filterStack == null || !filterStack.hasActiveSpatialEffects() || opticalFilter.handlesSpatialFilterStack(filterStack))
                        ) {
                            source.gpuScene3dRenderSpec(pose)
                        } else {
                            null
                        }
                        val gpuBytes = if (gpuSpec != null) {
                            opticalFilter.tryFilterGpuScene3dToBayer(
                                spec = gpuSpec,
                                exposure = exposure,
                                geometry = SENSOR_GEOMETRY,
                                destination = destination,
                                frameIndex = framesExposed,
                            )
                        } else {
                            -1
                        }
                        if (gpuSpec != null && gpuBytes > 0) {
                            syncSourceSeq = gpuSpec.sequence
                        } else {
                            val baseFrame = readout?.radiance ?: checkNotNull(sampleRadianceFrame(source, pose))
                            val litFrame = if (flashPlan.isActive) {
                                flashIlluminator.illuminate(baseFrame, exposure, flashPlan)
                            } else {
                                baseFrame
                            }
                            syncSourceSeq = litFrame.sequence
                            val frame = applySpatialFiltersSync(litFrame, filterStack, exposure, framesExposed, opticalFilter)
                            opticalFilter.filterRadianceFrame(
                                frame = frame,
                                exposure = exposure,
                                geometry = SENSOR_GEOMETRY,
                                destination = destination,
                                frameIndex = framesExposed,
                            )
                        }
                    }
                } else {
                    val directExposure = exposureWithDirectFilterTransmittance(exposure, filterStack)
                    val needsRadianceFrame = flashPlan.isActive || (filterStack != null && filterStack.hasActiveSpatialEffects())
                    val baseFrame = if (needsRadianceFrame) {
                        readout?.radiance ?: sampleRadianceFrame(source, pose)
                    } else {
                        null
                    }
                    if (baseFrame != null) {
                        val litFrame = if (flashPlan.isActive) {
                            flashIlluminator.illuminate(baseFrame, directExposure, flashPlan)
                        } else {
                            baseFrame
                        }
                        syncSourceSeq = litFrame.sequence
                        val frame = applySpatialFiltersSync(litFrame, filterStack, directExposure, framesExposed)
                        SceneFrameCodec.writeLinearRadianceToBayer(frame, directExposure, SENSOR_GEOMETRY, destination)
                    } else if (readout != null) {
                        syncSourceSeq = readout.packed.sequence
                        readoutBayer.writeCached(readout.packed, directExposure, SENSOR_GEOMETRY, destination)
                    } else {
                        syncSourceSeq = if (source is SceneSource3D && pose != null && (pose.hasViewTransform || source.currentPose.hasViewTransform)) {
                            source.renderForPose(pose).sequence
                        } else {
                            (source as? LiveStreamSceneSource)?.latestFrameSequence
                                ?: (source as? SceneSourceTelemetry)?.framesReceived
                                ?: 1L
                        }
                        source.radiance(directExposure, SENSOR_GEOMETRY, destination)
                    }
                }
                if (!asyncCopySkipped) {
                    val defectModel = activeDefectModel()
                    if (defectModel != null && destination.position() >= dstStartPos + FRAME_BYTES) {
                        val frameSlice = destination.duplicate()
                            .position(dstStartPos)
                            .limit(dstStartPos + FRAME_BYTES)
                            .slice()
                            .order(ByteOrder.LITTLE_ENDIAN)
                        if (defectModel.sensorWidth == SENSOR_WIDTH && defectModel.sensorHeight == SENSOR_HEIGHT) {
                            CmosDefectInjector.injectInPlace(
                                model = defectModel,
                                buffer = frameSlice,
                                width = SENSOR_WIDTH,
                                height = SENSOR_HEIGHT,
                                dstBitDepth = SENSOR_BIT_DEPTH,
                                offsetX = defectModel.obOffsetX,
                                offsetY = defectModel.obOffsetY,
                                iso = exposure.iso,
                            )
                        } else if (!isStillCapture) {
                            CmosDefectInjector.injectProjectedU16Le(
                                model = defectModel,
                                buffer = frameSlice,
                                dstWidth = SENSOR_WIDTH,
                                dstHeight = SENSOR_HEIGHT,
                                dstBitDepth = SENSOR_BIT_DEPTH,
                                iso = exposure.iso,
                            )
                        }
                    }
                }
                if (asyncPublishedGen >= 0L) {
                    val sig = mix64(0x4153594E4347454EL, asyncPublishedGen)
                    recordExposeGeneration(sig, alwaysBump = false)
                    lastAsyncExposedGen = asyncPublishedGen
                } else {
                    lastAsyncExposedGen = -1L
                    val sig = computeSyncStateSig(
                        source = source,
                        sourceSeq = syncSourceSeq,
                        poseKey = syncPoseKey,
                        exposure = exposure,
                        opticalFilter = opticalFilter,
                        filterStack = filterStack,
                        ibis = ibis,
                        flashStateSig = flashStateSig,
                    )
                    val unversionedFilter = opticalFilter != null && opticalFilter.enabled && opticalFilter.opticalStateVersion() < 0L
                    recordExposeGeneration(sig, alwaysBump = unversionedFilter)
                }
                framesExposed++
                if (!(values["loop"] as Boolean)) {
                    exhausted = true
                }
                return if (asyncCopySkipped) SensorPort.EXPOSE_UNCHANGED else FRAME_BYTES
            }

            override fun state(): Map<String, Any?> {
                val file = values["sourceFile"] as String
                val kind = values["sourceKind"] as String
                val provider = registry.findProvider(kind)
                val pipeline = when {
                    file.isEmpty() -> "unconfigured"
                    provider != null -> provider.pipelineStatus(kind)
                    else -> "UNSUPPORTED: unknown sourceKind $kind"
                }
                val base = LinkedHashMap<String, Any?>(super.state())
                base["pipeline"] = pipeline
                base["sourceCapability"] = provider?.capability?.name ?: SceneSourceCapability.UNSUPPORTED.name
                base["supportedSourceKinds"] = registry.registeredKinds().toList()
                base["framesExposed"] = framesExposed
                base["exhausted"] = exhausted
                base["opticsFilterActive"] = findOpticalFilter()?.enabled == true
                val filterStack = findOpticalFilterStack()
                base["opticalFilterStackActive"] = (filterStack?.enabled == true && filterStack.activeElements().isNotEmpty())
                base["opticalFilterTransmittance"] = filterStack?.totalTransmittance() ?: 1.0
                val activeSource = sceneSource
                val telemetry = activeSource as? SceneSourceTelemetry
                base["activeSourceRef"] = telemetry?.activeSourceRef ?: file
                base["sourceWidth"] = telemetry?.sourceWidth ?: 0
                base["sourceHeight"] = telemetry?.sourceHeight ?: 0
                base["hasDepthBuffer"] = telemetry?.hasDepthBuffer ?: false
                base["hasSceneAudio"] = (activeSource as? SceneAudioProvider)?.sceneAudioEnabled == true
                base["sceneDimension"] = when (activeSource) {
                    is SceneSource3D -> SceneDimension.DIM_3D.name
                    is SceneSource2D -> SceneDimension.DIM_2D.name
                    else -> "UNKNOWN"
                }
                if (activeSource is SceneSource3D) {
                    val p = activeSource.currentPose
                    base["cameraPose3D"] = linkedMapOf(
                        "posXM" to p.posXM,
                        "posYM" to p.posYM,
                        "posZM" to p.posZM,
                        "rollDeg" to p.rollDeg,
                        "pitchDeg" to p.pitchDeg,
                        "yawDeg" to p.yawDeg,
                        "ibisShiftXUm" to p.ibisShiftXUm,
                        "ibisShiftYUm" to p.ibisShiftYUm,
                        "ibisRollDeg" to p.ibisRollDeg,
                        "focalLengthMm" to p.focalLengthMm,
                    )
                } else if (activeSource is SceneSource2D && activeSource.virtualSubjectDistanceM != null) {
                    base["virtualSubjectDistanceM"] = activeSource.virtualSubjectDistanceM
                }
                base["lastSourceError"] = telemetry?.lastSourceError
                base["framesReceived"] = telemetry?.framesReceived ?: 0L
                base["framesDropped"] = telemetry?.framesDropped ?: 0L
                if (activeSource is StreamIngestSceneSource) {
                    base["streamIngestPort"] = activeSource.boundPort
                }
                val defSt = defectState
                val defModel = defSt.model
                base["cmosDefectCount"] = defModel?.size ?: 0
                base["cmosDefectHotActive"] = defModel?.hotCount ?: 0
                base["cmosDefectDeadActive"] = defModel?.deadCount ?: 0
                base["cmosDefectStuckActive"] = defModel?.stuckCount ?: 0
                base["cmosDefectSensorWidth"] = defModel?.sensorWidth ?: 0
                base["cmosDefectSensorHeight"] = defModel?.sensorHeight ?: 0
                base["cmosDefectContentHash"] = defModel?.let {
                    java.lang.Long.toUnsignedString(it.contentHash, 16).padStart(16, '0')
                } ?: ""
                return base
            }

            override fun saveSnapshot(): Map<String, Any?> = linkedMapOf(
                "schema" to snapshotSchemaVersion,
                "componentId" to id,
                "scalarValues" to saveScalarValues(),
                "framesExposed" to framesExposed,
                "exhausted" to exhausted,
            )

            override fun restoreSnapshot(data: Map<String, Any?>) {
                require(exactInt(data["schema"], "schema") == snapshotSchemaVersion) { "Unsupported snapshot schema for $id" }
                require(data["componentId"] == id) { "Snapshot componentId mismatch for $id" }
                require(data.keys == SNAPSHOT_KEYS_V1 || data.keys == SNAPSHOT_KEYS) {
                    "Unexpected keys in snapshot for $id"
                }
                val isLegacyV1 = data.keys == SNAPSHOT_KEYS_V1
                val nextFramesExposed = if (!isLegacyV1) {
                    exactLong(data["framesExposed"], "framesExposed").also {
                        require(it >= 0L) { "Negative framesExposed in snapshot for $id" }
                    }
                } else {
                    0L
                }
                val nextExhausted = if (!isLegacyV1) {
                    (data["exhausted"] as? Boolean)
                        ?: throw IllegalArgumentException("Snapshot exhausted for $id requires boolean")
                } else {
                    false
                }
                val supplied = data["scalarValues"] as? Map<*, *> ?: error("Missing scalar settings map for $id")
                require(supplied.keys.all { it is String && descriptor.settings.any { s -> s.key == it } }) {
                    "Unknown scalar setting key in snapshot for $id"
                }
                val nextScalars = LinkedHashMap<String, Any>(values)
                for (setting in descriptor.settings) {
                    if (!supplied.containsKey(setting.key)) {
                        if (setting.key in DEFECT_SETTING_KEYS) {
                            nextScalars[setting.key] = setting.default
                        }
                        continue
                    }
                    val validated = setting.validate(checkNotNull(supplied[setting.key]) { "Null setting ${setting.key} in $id" })
                    nextScalars[setting.key] = validated
                }
                val liveSourceFile = values["sourceFile"] as String
                val snapshotSourceFile = nextScalars["sourceFile"] as String
                val nextLoop = nextScalars["loop"] as Boolean
                if (!isLegacyV1) {
                    require(!(nextLoop && nextExhausted)) {
                        "Contradictory snapshot for $id: loop=true cannot be exhausted=true"
                    }
                    require(!(snapshotSourceFile.isEmpty() && (nextFramesExposed > 0L || nextExhausted))) {
                        "Contradictory snapshot for $id: unconfigured sourceFile cannot have framesExposed > 0 or exhausted=true"
                    }
                } else if (liveSourceFile.isNotEmpty() && snapshotSourceFile.isEmpty()) {
                    return
                }
                val nextDefects = resolveDefectState(nextScalars)
                val previous = sceneSource
                val nextSource = loadValidatedSource(nextScalars, existing = previous)
                if (previous !== nextSource) {
                    resetAsyncOpticsWorker()
                    previous?.close()
                } else {
                    clearReadout()
                }
                sceneSource = nextSource
                defectState = nextDefects
                defectRevisionCounter++
                values = nextScalars.toMap()
                framesExposed = nextFramesExposed
                exhausted = nextExhausted
                hasExposedFrame = false
                lastAsyncExposedGen = -1L
                frameGeneration.incrementAndGet()
            }

            override fun close() {
                shutterSyncSub?.close()
                shutterSyncSub = null
                trackedShutterPort = null
                resetAsyncOpticsWorker()
                sceneSource?.close()
                sceneSource = null
            }
        }
    }

    private data class ResolvedDefectState(
        val enabled: Boolean,
        val configPath: String,
        val config: CmosDefectConfig?,
        val model: CmosDefectModel?,
    ) {
        companion object {
            val EMPTY = ResolvedDefectState(false, "", null, null)
        }
    }

    /** Per-pixel conversion remains lazy, including when the readout is handed to the optics worker. */
    private class ReadoutImage(val packed: PackedRawFrame, subjectDistanceM: Double?) {
        val radiance by lazy {
            SceneFrameCodec.toLinearRgbFrame(packed).toRadianceFrame(
                dimension = if (packed.depthMeters == null) SceneDimension.DIM_2D else SceneDimension.DIM_3D,
                virtualSubjectDistanceM = subjectDistanceM,
                sequence = packed.sequence,
            )
        }
    }

    /**
     * Single-thread daemon worker offloading optical filtering for live-updating
     * streaming CMOS sources (`ffmpeg-pipe`, `screen-capture`, `stream-ingest`), 3D dynamic
     * scenes, and static `SceneSource2D` (`StaticImageSceneSource` / `JpegSceneSource`) LiveView.
     *
     * The first frame renders synchronously into the published buffer;
     * subsequent frames serve the published Bayer data while coalescing parameter/frame updates onto
     * the background worker so the ARM emulation owner thread never stalls.
     */
    private class AsyncOpticsWorker(private val frameBytes: Int) : AutoCloseable {
        private class PendingJob(
            val source: SceneSource,
            val readout: ReadoutImage?,
            val pose: CameraPose3D?,
            val poseKey: Long,
            val filter: OpticalSceneFilter,
            val filterStack: OpticalFilterStackPort?,
            val filterTransmittance: Double,
            val opticsVersion: Long,
            val sourceSeq: Long,
            val exposure: Exposure,
            val geometry: SensorGeometry,
            val frameIndex: Long,
        )

        private val lock = java.util.concurrent.locks.ReentrantLock()
        private val jobAvailable = lock.newCondition()
        private val jobCompleted = lock.newCondition()
        @Volatile
        private var closed = false
        private val buffers = PublishedBayerBuffers(frameBytes)
        private val exposureScaler = ExposureBayerScaler()
        private var hasReadyFrame: Boolean = false
        private var jobInFlight: Boolean = false
        private var publishedGeneration: Long = 0L
        private var publishedDurationNanos: Long = -1L
        private var publishedIso: Int = -1
        private var publishedAperture: Double = Double.NaN
        private var publishedTransmission: Double = 1.0
        private var publishedFilterTransmittance: Double = 1.0
        private var publishedBlackLevel: Int = 0
        private var publishedBitDepth: Int = 16
        private var publishedPoseKey: Long = 0L
        private var publishedFocalLengthMm: Double = Double.NaN
        private var publishedFocusDistanceM: Double = Double.NaN
        private var publishedOpticsVersion: Long = Long.MIN_VALUE
        private var publishedSeq: Long = -1L
        private var pendingJob: PendingJob? = null
        private var lastSubmittedSource: Any? = null
        private var lastSubmittedFilter: OpticalSceneFilter? = null
        private var lastSubmittedSeq: Long = -1L
        private var lastSubmittedPoseKey: Long = 0L
        private var lastSubmittedDurationNanos: Long = -1L
        private var lastSubmittedIso: Int = -1
        private var lastSubmittedLens: LensParameters? = null
        private var lastSubmittedFilterRev: Long = -1L
        private var lastSubmittedFilterTransBits: Long = 0L
        private var lastSubmittedOpticsVersion: Long = Long.MIN_VALUE
        private val workerFilterScratch = OpticalFilterScratch()
        private var workerR = FloatArray(0)
        private var workerG = FloatArray(0)
        private var workerB = FloatArray(0)
        private var workerSpatialSrcRed: FloatArray? = null
        private var workerSpatialSrcSeq: Long = -1L
        private var workerSpatialFilterRev: Long = -1L
        private var workerSpatialFrame: LinearRadianceFrame? = null
        private val syncFilterScratch = OpticalFilterScratch()
        private var syncR = FloatArray(0)
        private var syncG = FloatArray(0)
        private var syncB = FloatArray(0)

        private fun applySpatialWithBuffers(
            frame: LinearRadianceFrame,
            filterStack: OpticalFilterStackPort?,
            exposure: Exposure,
            frameIndex: Long,
            isWorker: Boolean,
            opticalFilter: OpticalSceneFilter? = null,
        ): LinearRadianceFrame {
            if (filterStack == null || !filterStack.hasActiveSpatialEffects()) return frame
            if (opticalFilter != null && opticalFilter.handlesSpatialFilterStack(filterStack)) return frame
            val filterRev = filterStack.revision
            if (isWorker) {
                val cached = workerSpatialFrame
                if (
                    cached != null &&
                    frame.sequence > 0L &&
                    workerSpatialSrcRed === frame.red &&
                    workerSpatialSrcSeq == frame.sequence &&
                    workerSpatialFilterRev == filterRev &&
                    cached.width == frame.width &&
                    cached.height == frame.height
                ) {
                    return cached
                }
            }
            val count = frame.width * frame.height
            val rBuf: FloatArray
            val gBuf: FloatArray
            val bBuf: FloatArray
            val scratch: OpticalFilterScratch
            if (isWorker) {
                if (workerR.size < count) {
                    workerR = FloatArray(count)
                    workerG = FloatArray(count)
                    workerB = FloatArray(count)
                }
                rBuf = workerR; gBuf = workerG; bBuf = workerB; scratch = workerFilterScratch
            } else {
                if (syncR.size < count) {
                    syncR = FloatArray(count)
                    syncG = FloatArray(count)
                    syncB = FloatArray(count)
                }
                rBuf = syncR; gBuf = syncG; bBuf = syncB; scratch = syncFilterScratch
            }
            System.arraycopy(frame.red, 0, rBuf, 0, count)
            System.arraycopy(frame.green, 0, gBuf, 0, count)
            System.arraycopy(frame.blue, 0, bBuf, 0, count)
            val filterCtx = OpticalFilterContext(
                depthMeters = frame.depthMeters,
                fNumber = exposure.lens.aperture,
                focalLengthMm = exposure.lens.focalLengthMm,
                focusDistanceM = exposure.lens.focusDistanceM,
                rollDeg = frame.pose.rollDeg,
                pitchDeg = frame.pose.pitchDeg,
                frameIndex = frameIndex,
            )
            filterStack.applySpatialStack(rBuf, gBuf, bBuf, frame.width, frame.height, scratch, filterCtx)
            val outFrame = LinearRadianceFrame(
                width = frame.width,
                height = frame.height,
                red = rBuf,
                green = gBuf,
                blue = bBuf,
                depthMeters = frame.depthMeters,
                dimension = frame.dimension,
                virtualSubjectDistanceM = frame.virtualSubjectDistanceM,
                pose = frame.pose,
                sequence = mixSpatialSequence(frame.sequence, filterRev),
            )
            if (isWorker) {
                workerSpatialSrcRed = frame.red
                workerSpatialSrcSeq = frame.sequence
                workerSpatialFilterRev = filterRev
                workerSpatialFrame = outFrame
            }
            return outFrame
        }

        private val thread: Thread = Thread(::workerLoop, "fuji-cmos-optics-worker").apply {
            isDaemon = true
            start()
        }

        private fun computeExposureScale(
            durationNanos: Long,
            iso: Int,
            aperture: Double,
            transmission: Double,
            filterTransmittance: Double,
        ): Double {
            if (durationNanos <= 0L || iso <= 0 || aperture <= 0.0 || transmission <= 0.0 || filterTransmittance <= 0.0) {
                return 0.0
            }
            val invF = 1.0 / aperture
            val scale = durationNanos.toDouble() * iso.toDouble() * transmission * filterTransmittance * invF * invF
            return if (scale.isFinite() && scale > 0.0) scale else 0.0
        }

        fun submitWarmup(
            source: SceneSource,
            pose: CameraPose3D?,
            opticalFilter: OpticalSceneFilter,
            filterStack: OpticalFilterStackPort?,
            exposure: Exposure,
            geometry: SensorGeometry,
        ) {
            val poseKey = pose?.quantizedFullKey() ?: 0L
            val liveSeq = (source as? LiveStreamSceneSource)?.latestFrameSequence ?: -1L
            val filterRev = filterStack?.revision ?: 0L
            val filterTrans = filterStack?.totalTransmittance() ?: 1.0
            val filterTransBits = filterTrans.toRawBits()
            val opticsVer = opticalFilter.opticalStateVersion()
            lock.lock()
            try {
                if (closed || hasReadyFrame) return
                lastSubmittedSource = source
                lastSubmittedFilter = opticalFilter
                if (liveSeq >= 0L) lastSubmittedSeq = liveSeq
                lastSubmittedPoseKey = poseKey
                lastSubmittedDurationNanos = exposure.durationNanos
                lastSubmittedIso = exposure.iso
                lastSubmittedLens = exposure.lens
                lastSubmittedFilterRev = filterRev
                lastSubmittedFilterTransBits = filterTransBits
                lastSubmittedOpticsVersion = opticsVer
                pendingJob = PendingJob(
                    source = source,
                    readout = null,
                    pose = pose,
                    poseKey = poseKey,
                    filter = opticalFilter,
                    filterStack = filterStack,
                    filterTransmittance = filterTrans,
                    opticsVersion = opticsVer,
                    sourceSeq = liveSeq,
                    exposure = exposure,
                    geometry = geometry,
                    frameIndex = 0L,
                )
                jobAvailable.signalAll()
            } finally {
                lock.unlock()
            }
        }

        fun exposeDoubleBuffered(
            source: SceneSource,
            readout: ReadoutImage?,
            pose: CameraPose3D?,
            opticalFilter: OpticalSceneFilter,
            filterStack: OpticalFilterStackPort?,
            exposure: Exposure,
            geometry: SensorGeometry,
            frameIndex: Long,
            destination: java.nio.ByteBuffer,
            periodicRefresh: Boolean = false,
            skipCopyIfAsyncGen: Long = -1L,
        ): Long {
            val poseKey = pose?.quantizedFullKey() ?: 0L
            val liveSeq = readout?.packed?.sequence ?: (source as? LiveStreamSceneSource)?.latestFrameSequence ?: -1L
            val filterRev = filterStack?.revision ?: 0L
            val filterTrans = filterStack?.totalTransmittance() ?: 1.0
            val filterTransBits = filterTrans.toRawBits()
            val opticsVer = opticalFilter.opticalStateVersion()
            var readyRef: ByteArray? = null
            var readyGen = 0L
            var pubDuration = -1L
            var pubIso = -1
            var pubAperture = Double.NaN
            var pubTrans = 1.0
            var pubFilterTrans = 1.0
            var pubBlackLevel = 0
            var pubBitDepth = geometry.bitDepth
            var pubPoseKey = 0L
            var pubFocal = Double.NaN
            var pubFocus = Double.NaN
            var pubOpticsVer = Long.MIN_VALUE
            var pubSeq = -1L
            lock.lock()
            try {
                while (
                    !closed &&
                    !hasReadyFrame &&
                    lastSubmittedSource === source &&
                    lastSubmittedFilter === opticalFilter &&
                    (jobInFlight || pendingJob != null)
                ) {
                    try {
                        jobCompleted.await()
                    } catch (_: InterruptedException) {
                        Thread.currentThread().interrupt()
                        break
                    }
                }
                if (hasReadyFrame && lastSubmittedSource === source && lastSubmittedFilter === opticalFilter) {
                    readyRef = buffers.pinForOwner()
                    readyGen = publishedGeneration
                    pubDuration = publishedDurationNanos
                    pubIso = publishedIso
                    pubAperture = publishedAperture
                    pubTrans = publishedTransmission
                    pubFilterTrans = publishedFilterTransmittance
                    pubBlackLevel = publishedBlackLevel
                    pubBitDepth = publishedBitDepth
                    pubPoseKey = publishedPoseKey
                    pubFocal = publishedFocalLengthMm
                    pubFocus = publishedFocusDistanceM
                    pubOpticsVer = publishedOpticsVersion
                    pubSeq = publishedSeq
                }
            } finally {
                lock.unlock()
            }

            if (readyRef == null) {
                val rawFrame = readout?.radiance ?: checkNotNull(sampleRadianceFrame(source, pose))
                val frame = applySpatialWithBuffers(rawFrame, filterStack, exposure, frameIndex, isWorker = false, opticalFilter = opticalFilter)
                val effectiveSeq = if (liveSeq >= 0L) liveSeq else rawFrame.sequence
                val blackLevel = opticalFilter.sensorBlackLevelAdu(geometry.bitDepth)
                lock.lock()
                val gen: Long
                try {
                    val target = buffers.front
                    opticalFilter.filterRadianceFrame(
                        frame = frame,
                        exposure = exposure,
                        geometry = geometry,
                        destination = java.nio.ByteBuffer.wrap(target),
                        frameIndex = frameIndex,
                    )
                    hasReadyFrame = true
                    gen = ++publishedGeneration
                    publishedDurationNanos = exposure.durationNanos
                    publishedIso = exposure.iso
                    publishedAperture = exposure.lens.aperture
                    publishedTransmission = exposure.lens.transmission
                    publishedFilterTransmittance = filterTrans
                    publishedBlackLevel = blackLevel
                    publishedBitDepth = geometry.bitDepth
                    publishedPoseKey = poseKey
                    publishedFocalLengthMm = exposure.lens.focalLengthMm
                    publishedFocusDistanceM = exposure.lens.focusDistanceM
                    publishedOpticsVersion = opticsVer
                    publishedSeq = effectiveSeq
                    lastSubmittedSource = source
                    lastSubmittedFilter = opticalFilter
                    lastSubmittedSeq = effectiveSeq
                    lastSubmittedPoseKey = poseKey
                    lastSubmittedDurationNanos = exposure.durationNanos
                    lastSubmittedIso = exposure.iso
                    lastSubmittedLens = exposure.lens
                    lastSubmittedFilterRev = filterRev
                    lastSubmittedFilterTransBits = filterTransBits
                    lastSubmittedOpticsVersion = opticsVer
                    destination.put(target, 0, frameBytes)
                } finally {
                    lock.unlock()
                }
                return gen
            }

            // Zero-lag AE exposure feedback: when firmware adjusts shutter/ISO/aperture/ND before
            // the background optics worker finishes, reflect linear brightness immediately on frame 0
            // so AE metering never suffers 1-3 frame feedback lag / PID overshoot oscillation!
            val pubScale = computeExposureScale(pubDuration, pubIso, pubAperture, pubTrans, pubFilterTrans)
            val reqScale = computeExposureScale(
                exposure.durationNanos,
                exposure.iso,
                exposure.lens.aperture,
                exposure.lens.transmission,
                filterTrans,
            )
            val evRatio = if (pubScale > 0.0 && reqScale > 0.0) reqScale / pubScale else 1.0
            val exposureChanged = pubDuration > 0L && kotlin.math.abs(evRatio - 1.0) > 1e-3

            // Large exposure jump (>1 EV) saturation guard: when Stage-1 optical cache is hot and only
            // exposure/ISO/ND changed (optics/pose/sequence unchanged), run instant synchronous Stage-2
            // CMOS readout (<1.5 ms) instead of scaling already-clipped highlights.
            val isLargeJump = exposureChanged && (evRatio < 0.5 || evRatio > 2.0)
            val sameOpticsForHotSync = isLargeJump &&
                poseKey == pubPoseKey &&
                exposure.lens.aperture == pubAperture &&
                exposure.lens.focalLengthMm == pubFocal &&
                exposure.lens.focusDistanceM == pubFocus &&
                opticsVer >= 0L &&
                opticsVer == pubOpticsVer &&
                (liveSeq < 0L || liveSeq == pubSeq) &&
                opticalFilter.hasHotStage1CacheForExposureOnlyChange()
            if (sameOpticsForHotSync) {
                val rawFrame = readout?.radiance ?: sampleRadianceFrame(source, pose)
                if (rawFrame != null) {
                    val frame = applySpatialWithBuffers(rawFrame, filterStack, exposure, frameIndex, isWorker = false, opticalFilter = opticalFilter)
                    val effectiveSeq = if (liveSeq >= 0L) liveSeq else rawFrame.sequence
                    val blackLevel = opticalFilter.sensorBlackLevelAdu(geometry.bitDepth)
                    lock.lock()
                    val gen: Long
                    try {
                        val target = buffers.front
                        opticalFilter.filterRadianceFrame(
                            frame = frame,
                            exposure = exposure,
                            geometry = geometry,
                            destination = java.nio.ByteBuffer.wrap(target),
                            frameIndex = frameIndex,
                        )
                        hasReadyFrame = true
                        gen = ++publishedGeneration
                        publishedDurationNanos = exposure.durationNanos
                        publishedIso = exposure.iso
                        publishedAperture = exposure.lens.aperture
                        publishedTransmission = exposure.lens.transmission
                        publishedFilterTransmittance = filterTrans
                        publishedBlackLevel = blackLevel
                        publishedBitDepth = geometry.bitDepth
                        publishedPoseKey = poseKey
                        publishedFocalLengthMm = exposure.lens.focalLengthMm
                        publishedFocusDistanceM = exposure.lens.focusDistanceM
                        publishedOpticsVersion = opticsVer
                        publishedSeq = effectiveSeq
                        lastSubmittedSource = source
                        lastSubmittedFilter = opticalFilter
                        lastSubmittedSeq = effectiveSeq
                        lastSubmittedPoseKey = poseKey
                        lastSubmittedDurationNanos = exposure.durationNanos
                        lastSubmittedIso = exposure.iso
                        lastSubmittedLens = exposure.lens
                        lastSubmittedFilterRev = filterRev
                        lastSubmittedFilterTransBits = filterTransBits
                        lastSubmittedOpticsVersion = opticsVer
                        destination.put(target, 0, frameBytes)
                    } finally {
                        lock.unlock()
                    }
                    return gen
                }
            }

            val outToken = if (!exposureChanged) {
                readyGen
            } else {
                val scaledMix = ((readyGen * 0x9E3779B97F4A7C15UL.toLong()) xor
                    (reqScale.toRawBits() * 0xBF58476D1CE4E5B9UL.toLong())) and Long.MAX_VALUE
                if (scaledMix == readyGen) (scaledMix xor 1L) else scaledMix
            }
            val skippedCopy = skipCopyIfAsyncGen > 0L && outToken == skipCopyIfAsyncGen
            if (!skippedCopy) {
                if (exposureChanged) {
                    exposureScaler.copy(readyRef, destination, evRatio, pubBlackLevel, pubBitDepth, sourceGeneration = readyGen)
                } else {
                    destination.put(readyRef, 0, frameBytes)
                }
            }

            lock.lock()
            try {
                if (!closed) {
                    val seqChanged = liveSeq >= 0L && liveSeq != lastSubmittedSeq
                    val paramsChanged = poseKey != lastSubmittedPoseKey ||
                        lastSubmittedDurationNanos != exposure.durationNanos ||
                        lastSubmittedIso != exposure.iso ||
                        lastSubmittedLens != exposure.lens ||
                        lastSubmittedFilterRev != filterRev ||
                        lastSubmittedFilterTransBits != filterTransBits ||
                        opticsVer < 0L ||
                        lastSubmittedOpticsVersion != opticsVer
                    if (seqChanged || paramsChanged || (periodicRefresh && (frameIndex and 3L) == 0L)) {
                        if (liveSeq >= 0L) lastSubmittedSeq = liveSeq
                        lastSubmittedPoseKey = poseKey
                        lastSubmittedDurationNanos = exposure.durationNanos
                        lastSubmittedIso = exposure.iso
                        lastSubmittedLens = exposure.lens
                        lastSubmittedFilterRev = filterRev
                        lastSubmittedFilterTransBits = filterTransBits
                        lastSubmittedOpticsVersion = opticsVer
                        pendingJob = PendingJob(
                            source = source,
                            readout = readout,
                            pose = pose,
                            poseKey = poseKey,
                            filter = opticalFilter,
                            filterStack = filterStack,
                            filterTransmittance = filterTrans,
                            opticsVersion = opticsVer,
                            sourceSeq = liveSeq,
                            exposure = exposure,
                            geometry = geometry,
                            frameIndex = frameIndex,
                        )
                        jobAvailable.signalAll()
                    }
                }
            } finally {
                lock.unlock()
            }
            return if (skippedCopy) -outToken else outToken
        }

        private fun workerLoop() {
            while (true) {
                val job = lock.lock().let {
                    try {
                        while (!closed && pendingJob == null) {
                            try {
                                jobAvailable.await()
                            } catch (_: InterruptedException) {
                                if (closed) return
                            }
                        }
                        if (closed) return
                        val next = pendingJob
                        pendingJob = null
                        if (next != null) jobInFlight = true
                        next
                    } finally {
                        lock.unlock()
                    }
                } ?: continue

                try {
                    runCatching {
                        if (!job.filter.enabled) return@runCatching
                        val target = buffers.back
                        val gpuSpec = if (job.source is SceneSource3D && job.pose != null && job.filter.supportsGpuScene3d() &&
                            (job.filterStack == null || !job.filterStack.hasActiveSpatialEffects() || job.filter.handlesSpatialFilterStack(job.filterStack))
                        ) {
                            job.source.gpuScene3dRenderSpec(job.pose)
                        } else {
                            null
                        }
                        val gpuWritten = if (gpuSpec != null) {
                            job.filter.tryFilterGpuScene3dToBayer(
                                spec = gpuSpec,
                                exposure = job.exposure,
                                geometry = job.geometry,
                                destination = java.nio.ByteBuffer.wrap(target),
                                frameIndex = job.frameIndex,
                            )
                        } else {
                            -1
                        }
                        var publishedSeqFromJob = job.sourceSeq
                        if (gpuWritten <= 0) {
                            val rawFrame = job.readout?.radiance ?: sampleRadianceFrame(job.source, job.pose) ?: return@runCatching
                            if (publishedSeqFromJob < 0L) publishedSeqFromJob = rawFrame.sequence
                            val frame = applySpatialWithBuffers(rawFrame, job.filterStack, job.exposure, job.frameIndex, isWorker = true, opticalFilter = job.filter)
                            job.filter.filterRadianceFrame(
                                frame = frame,
                                exposure = job.exposure,
                                geometry = job.geometry,
                                destination = java.nio.ByteBuffer.wrap(target),
                                frameIndex = job.frameIndex,
                            )
                        } else if (publishedSeqFromJob < 0L && gpuSpec != null) {
                            publishedSeqFromJob = gpuSpec.sequence
                        }
                        val blackLevel = job.filter.sensorBlackLevelAdu(job.geometry.bitDepth)
                        lock.lock()
                        try {
                            if (!closed && lastSubmittedSource === job.source && lastSubmittedFilter === job.filter) {
                                buffers.publishBack()
                                hasReadyFrame = true
                                publishedGeneration++
                                publishedDurationNanos = job.exposure.durationNanos
                                publishedIso = job.exposure.iso
                                publishedAperture = job.exposure.lens.aperture
                                publishedTransmission = job.exposure.lens.transmission
                                publishedFilterTransmittance = job.filterTransmittance
                                publishedBlackLevel = blackLevel
                                publishedBitDepth = job.geometry.bitDepth
                                publishedPoseKey = job.poseKey
                                publishedFocalLengthMm = job.exposure.lens.focalLengthMm
                                publishedFocusDistanceM = job.exposure.lens.focusDistanceM
                                publishedOpticsVersion = job.opticsVersion
                                publishedSeq = publishedSeqFromJob
                            }
                        } finally {
                            lock.unlock()
                        }
                    }
                } finally {
                    lock.lock()
                    try {
                        jobInFlight = false
                        jobCompleted.signalAll()
                    } finally {
                        lock.unlock()
                    }
                }
            }
        }

        override fun close() {
            lock.lock()
            try {
                if (closed) return
                closed = true
                pendingJob = null
                jobInFlight = false
                hasReadyFrame = false
                jobAvailable.signalAll()
                jobCompleted.signalAll()
            } finally {
                lock.unlock()
            }
            thread.interrupt()
            runCatching { thread.join(1_000L) }
        }
    }

    /**
     * Multi-slot asynchronous fused Optics->CMOS->ISP worker for continuous relaxed LiveView.
     *
     * Maintains up to 4 independent pipeline geometry slots (e.g., 1024x768 LV1 + 640x480/320x240 LV0,
     * with/without stats) with safe owner-pinning triple buffers so cold-start frame 0 executes
     * synchronously while all subsequent frames return the latest completed GPU output immediately
     * and coalesce background GPU refreshes with zero emulation owner-thread stalls.
     */
    private class AsyncFusedIspWorker : AutoCloseable {
        private data class SlotKey(
            val dstWidth: Int,
            val dstHeight: Int,
            val dstStrideBytes: Int,
            val outputFormat: Int,
            val wantStats: Boolean,
        )

        private class PendingFusedJob(
            val request: LiveViewIspFusionRequest,
            val readout: ReadoutImage?,
            val pose: CameraPose3D?,
            val frameIndex: Long,
            val contentSig: Long,
            val renderFn: (LiveViewIspFusionRequest, ByteArray, ByteArray?, ReadoutImage?, CameraPose3D?, Long) -> Boolean,
        )

        private class Slot(val key: SlotKey, val yBytesNeeded: Int, val uvBytesNeeded: Int) {
            var frontY: ByteArray = ByteArray(yBytesNeeded)
            var backY: ByteArray = ByteArray(yBytesNeeded)
            var spareY: ByteArray? = null
            var ownerPinnedY: ByteArray? = null
            var frontUv: ByteArray = ByteArray(uvBytesNeeded)
            var backUv: ByteArray = ByteArray(uvBytesNeeded)
            var spareUv: ByteArray? = null
            var ownerPinnedUv: ByteArray? = null
            val frontStats: IntArray = IntArray(if (key.wantStats) LiveViewIspFusionRequest.STATS_OUTPUT_WORDS else 0)
            val backStats: IntArray = IntArray(if (key.wantStats) LiveViewIspFusionRequest.STATS_OUTPUT_WORDS else 0)
            var frontStatsProduced: Boolean = false
            var frontStatsGpuMs: Double = 0.0
            var hasReady: Boolean = false
            var jobInFlight: Boolean = false
            var generation: Long = 0L
            var frontContentSig: Long = 0L
            var lastSubmittedSource: Any? = null
            var lastSubmittedFilter: OpticalSceneFilter? = null
            var lastSubmittedContentSig: Long = Long.MIN_VALUE
            var lastSubmittedSeq: Long = Long.MIN_VALUE
            var lastSubmittedTick: Long = Long.MIN_VALUE
            var lastUsedSeq: Long = 0L
            var pendingJob: PendingFusedJob? = null
        }

        private val lock = java.util.concurrent.locks.ReentrantLock()
        private val jobAvailable = lock.newCondition()
        @Volatile
        private var closed = false
        private val slots = ArrayList<Slot>(4)
        private var slotCursor: Long = 0L
        private var lutCacheRRef: IntArray? = null
        private var lutCacheRCopy: IntArray? = null
        private var lutCacheRSig: Long = 0L
        private var lutCacheGRef: IntArray? = null
        private var lutCacheGCopy: IntArray? = null
        private var lutCacheGSig: Long = 0L
        private var lutCacheBRef: IntArray? = null
        private var lutCacheBCopy: IntArray? = null
        private var lutCacheBSig: Long = 0L
        private var ccmCacheRef: IntArray? = null
        private var ccmCacheCopy: IntArray? = null
        private var ccmCacheSig: Long = 0L
        private var yuvCacheRef: IntArray? = null
        private var yuvCacheCopy: IntArray? = null
        private var yuvCacheSig: Long = 0L
        private val thread: Thread = Thread(::workerLoop, "fuji-cmos-fused-isp-worker").apply {
            isDaemon = true
            start()
        }

        private fun hashIntArray(arr: IntArray?): Long {
            if (arr == null || arr.isEmpty()) return 0L
            var h = -3750763034362895579L
            for (v in arr) {
                h = (h xor v.toLong()) * 1099511628211L
            }
            return h xor (h ushr 32)
        }

        private fun snapshotMatrix(src: IntArray?, sig: Long, isCcm: Boolean): IntArray? {
            if (src == null) return null
            return if (isCcm) {
                val cur = ccmCacheCopy
                if (cur != null && ccmCacheSig == sig && (ccmCacheRef === src || java.util.Arrays.equals(cur, src))) cur
                else src.copyOf().also { ccmCacheRef = src; ccmCacheCopy = it; ccmCacheSig = sig }
            } else {
                val cur = yuvCacheCopy
                if (cur != null && yuvCacheSig == sig && (yuvCacheRef === src || java.util.Arrays.equals(cur, src))) cur
                else src.copyOf().also { yuvCacheRef = src; yuvCacheCopy = it; yuvCacheSig = sig }
            }
        }

        private fun snapshotLut(src: IntArray?, sig: Long, channel: Int): IntArray? {
            if (src == null) return null
            return when (channel) {
                0 -> {
                    val cur = lutCacheRCopy
                    if (cur != null && lutCacheRSig == sig && (lutCacheRRef === src || java.util.Arrays.equals(cur, src))) cur
                    else src.copyOf().also { lutCacheRRef = src; lutCacheRCopy = it; lutCacheRSig = sig }
                }
                1 -> {
                    val cur = lutCacheGCopy
                    if (cur != null && lutCacheGSig == sig && (lutCacheGRef === src || java.util.Arrays.equals(cur, src))) cur
                    else src.copyOf().also { lutCacheGRef = src; lutCacheGCopy = it; lutCacheGSig = sig }
                }
                else -> {
                    val cur = lutCacheBCopy
                    if (cur != null && lutCacheBSig == sig && (lutCacheBRef === src || java.util.Arrays.equals(cur, src))) cur
                    else src.copyOf().also { lutCacheBRef = src; lutCacheBCopy = it; lutCacheBSig = sig }
                }
            }
        }

        private fun computeContentSig(
            source: SceneSource,
            sourceSeq: Long,
            poseKey: Long,
            opticalFilter: OpticalSceneFilter,
            filterStack: OpticalFilterStackPort?,
            ibis: IbisShiftPort?,
            opticsVer: Long,
            req: LiveViewIspFusionRequest,
            ccmSig: Long,
            yuvSig: Long,
            lutRSig: Long,
            lutGSig: Long,
            lutBSig: Long,
        ): Long {
            var h = 1469598103934665603L
            fun mix(v: Long) { h = (h xor v) * 1099511628211L }
            mix(System.identityHashCode(source).toLong())
            mix(sourceSeq)
            mix(poseKey)
            mix(req.exposure.durationNanos)
            mix(req.exposure.iso.toLong())
            mix(req.exposure.lens.hashCode().toLong())
            mix(System.identityHashCode(opticalFilter).toLong())
            mix(opticsVer)
            mix(filterStack?.revision ?: 0L)
            mix((filterStack?.totalTransmittance() ?: 1.0).toRawBits())
            if (ibis != null) {
                mix(ibis.ibisMode.toLong())
                mix(ibis.shiftXUm.toRawBits())
                mix(ibis.shiftYUm.toRawBits())
                mix(ibis.rollDeg.toRawBits())
            }
            mix(req.flags.toLong())
            mix(req.offX.toLong())
            mix(req.offY.toLong())
            mix(req.fitW.toLong())
            mix(req.fitH.toLong())
            mix(req.gainR1024.toLong())
            mix(req.gainG1024.toLong())
            mix(req.gainB1024.toLong())
            mix(req.yuvShift.toLong())
            mix(req.peakingThreshold.toLong())
            mix(req.peakingHiY.toLong())
            mix(req.peakingHiCb.toLong())
            mix(req.peakingHiCr.toLong())
            mix(ccmSig)
            mix(yuvSig)
            mix(lutRSig)
            mix(lutGSig)
            mix(lutBSig)
            req.statsRequest?.let { sr -> mix(sr.hashCode().toLong()) }
            return h xor (h ushr 31)
        }

        private fun getOrCreateSlotLocked(key: SlotKey, yNeeded: Int, uvNeeded: Int): Slot {
            for (s in slots) {
                if (s.key == key && s.yBytesNeeded == yNeeded && s.uvBytesNeeded == uvNeeded) {
                    s.lastUsedSeq = ++slotCursor
                    return s
                }
            }
            if (slots.size >= 4) {
                var evictIdx = -1
                var minSeq = Long.MAX_VALUE
                for (i in slots.indices) {
                    val s = slots[i]
                    if (!s.jobInFlight && s.pendingJob == null && s.ownerPinnedY == null && s.lastUsedSeq < minSeq) {
                        minSeq = s.lastUsedSeq
                        evictIdx = i
                    }
                }
                if (evictIdx >= 0) slots.removeAt(evictIdx)
            }
            return Slot(key, yNeeded, uvNeeded).also {
                it.lastUsedSeq = ++slotCursor
                slots.add(it)
            }
        }

        fun exposeDoubleBuffered(
            source: SceneSource,
            readout: ReadoutImage?,
            pose: CameraPose3D?,
            opticalFilter: OpticalSceneFilter,
            filterStack: OpticalFilterStackPort?,
            ibis: IbisShiftPort?,
            request: LiveViewIspFusionRequest,
            outYOrPacked: ByteArray,
            outUvPlane: ByteArray?,
            frameIndex: Long,
            renderFn: (LiveViewIspFusionRequest, ByteArray, ByteArray?, ReadoutImage?, CameraPose3D?, Long) -> Boolean,
            onServed: (sig: Long) -> Unit,
        ): Boolean {
            val statsWords = request.outStatsWords
            val wantStats = request.statsRequest != null && statsWords != null &&
                statsWords.size >= LiveViewIspFusionRequest.STATS_OUTPUT_WORDS
            val semiPlanar = request.outputFormat == LiveViewIspFusionRequest.FMT_NV16 ||
                request.outputFormat == LiveViewIspFusionRequest.FMT_NV12
            val rowBytes = if (semiPlanar) request.dstWidth else request.dstWidth * 2
            val effStride = maxOf(request.dstStrideBytes, rowBytes)
            val yNeeded = if (request.dstHeight <= 0 || effStride <= 0 || rowBytes <= 0) 0 else ((request.dstHeight - 1) * effStride + rowBytes)
            val uvHeight = if (!semiPlanar) 0 else if (request.outputFormat == LiveViewIspFusionRequest.FMT_NV12) request.dstHeight / 2 else request.dstHeight
            val uvNeeded = if (uvHeight <= 0 || outUvPlane == null) 0 else ((uvHeight - 1) * effStride + request.dstWidth)
            if (yNeeded <= 0 || outYOrPacked.size < yNeeded || (uvNeeded > 0 && (outUvPlane == null || outUvPlane.size < uvNeeded))) {
                return false
            }

            val poseKey = pose?.quantizedFullKey() ?: 0L
            val liveSeq = readout?.packed?.sequence ?: (source as? LiveStreamSceneSource)?.latestFrameSequence ?: -1L
            val opticsVer = opticalFilter.opticalStateVersion()
            val colorSig = request.colorPipelineSignature
            val ccmSig: Long
            val yuvSig: Long
            val lutRSig: Long
            val lutGSig: Long
            val lutBSig: Long
            if (colorSig != 0L) {
                ccmSig = if (request.ccm != null) colorSig else 0L
                yuvSig = if (request.yuvMat != null) colorSig else 0L
                lutRSig = if (request.lutR != null) colorSig else 0L
                lutGSig = if (request.lutG != null) colorSig else 0L
                lutBSig = if (request.lutB != null) colorSig else 0L
            } else {
                ccmSig = hashIntArray(request.ccm)
                yuvSig = hashIntArray(request.yuvMat)
                lutRSig = hashIntArray(request.lutR)
                lutGSig = hashIntArray(request.lutG)
                lutBSig = hashIntArray(request.lutB)
            }
            val contentSig = computeContentSig(
                source = source,
                sourceSeq = liveSeq,
                poseKey = poseKey,
                opticalFilter = opticalFilter,
                filterStack = filterStack,
                ibis = ibis,
                opticsVer = opticsVer,
                req = request,
                ccmSig = ccmSig,
                yuvSig = yuvSig,
                lutRSig = lutRSig,
                lutGSig = lutGSig,
                lutBSig = lutBSig,
            )
            val slotKey = SlotKey(request.dstWidth, request.dstHeight, request.dstStrideBytes, request.outputFormat, wantStats)

            var slot: Slot? = null
            var frontYCopy: ByteArray? = null
            var frontUvCopy: ByteArray? = null
            var servedGen = 0L
            var servedSig = 0L
            var servedStatsGpuMs = 0.0
            var statsWordsSnap: IntArray? = null

            lock.lock()
            try {
                if (closed) return false
                val s = getOrCreateSlotLocked(slotKey, yNeeded, uvNeeded)
                slot = s
                if (s.hasReady && s.lastSubmittedSource === source && s.lastSubmittedFilter === opticalFilter) {
                    s.ownerPinnedY = s.frontY
                    frontYCopy = s.frontY
                    if (uvNeeded > 0) {
                        s.ownerPinnedUv = s.frontUv
                        frontUvCopy = s.frontUv
                    }
                    servedGen = s.generation
                    servedSig = s.frontContentSig
                    servedStatsGpuMs = s.frontStatsGpuMs
                    if (wantStats && s.frontStatsProduced) {
                        statsWordsSnap = s.frontStats
                    }
                }
            } finally {
                lock.unlock()
            }

            if (frontYCopy == null) {
                // Frame 0 synchronous render so the first displayed/AE frame is immediately populated.
                val s = slot
                val syncStats = if (wantStats) s.backStats else null
                val syncReq = LiveViewIspFusionRequest(
                    exposure = request.exposure,
                    dstWidth = request.dstWidth,
                    dstHeight = request.dstHeight,
                    dstStrideBytes = request.dstStrideBytes,
                    outputFormat = request.outputFormat,
                    flags = request.flags,
                    offX = request.offX,
                    offY = request.offY,
                    fitW = request.fitW,
                    fitH = request.fitH,
                    gainR1024 = request.gainR1024,
                    gainG1024 = request.gainG1024,
                    gainB1024 = request.gainB1024,
                    yuvShift = request.yuvShift,
                    ccm = request.ccm,
                    yuvMat = request.yuvMat,
                    lutR = request.lutR,
                    lutG = request.lutG,
                    lutB = request.lutB,
                    peakingThreshold = request.peakingThreshold,
                    peakingHiY = request.peakingHiY,
                    peakingHiCb = request.peakingHiCb,
                    peakingHiCr = request.peakingHiCr,
                    statsRequest = if (wantStats) request.statsRequest else null,
                    outStatsWords = syncStats,
                    asyncAllowed = false,
                    colorPipelineSignature = request.colorPipelineSignature,
                )
                val ok = renderFn(syncReq, s.backY, if (uvNeeded > 0) s.backUv else null, readout, pose, frameIndex)
                if (!ok) return false
                lock.lock()
                val gen: Long
                try {
                    val tmpY = s.frontY; s.frontY = s.backY; s.backY = tmpY
                    if (uvNeeded > 0) {
                        val tmpUv = s.frontUv; s.frontUv = s.backUv; s.backUv = tmpUv
                    }
                    if (wantStats && syncReq.statsProduced && syncStats != null) {
                        System.arraycopy(syncStats, 0, s.frontStats, 0, LiveViewIspFusionRequest.STATS_OUTPUT_WORDS)
                        s.frontStatsProduced = true
                        s.frontStatsGpuMs = syncReq.statsGpuMs
                    } else {
                        s.frontStatsProduced = false
                    }
                    s.hasReady = true
                    gen = ++s.generation
                    s.frontContentSig = contentSig
                    s.lastSubmittedSource = source
                    s.lastSubmittedFilter = opticalFilter
                    s.lastSubmittedContentSig = contentSig
                    s.lastSubmittedSeq = liveSeq
                    s.lastSubmittedTick = request.exposure.startTick
                    s.ownerPinnedY = s.frontY
                    frontYCopy = s.frontY
                    if (uvNeeded > 0) {
                        s.ownerPinnedUv = s.frontUv
                        frontUvCopy = s.frontUv
                    }
                    if (wantStats && s.frontStatsProduced) {
                        statsWordsSnap = s.frontStats
                        servedStatsGpuMs = s.frontStatsGpuMs
                    }
                } finally {
                    lock.unlock()
                }
                try {
                    val fY = frontYCopy
                    val fUv = frontUvCopy
                    val stSnap = statsWordsSnap
                    if (fY != null) {
                        System.arraycopy(fY, 0, outYOrPacked, 0, yNeeded)
                    }
                    if (uvNeeded > 0 && outUvPlane != null && fUv != null) {
                        System.arraycopy(fUv, 0, outUvPlane, 0, uvNeeded)
                    }
                    if (wantStats && stSnap != null && statsWords != null) {
                        System.arraycopy(stSnap, 0, statsWords, 0, LiveViewIspFusionRequest.STATS_OUTPUT_WORDS)
                        request.statsProduced = true
                        request.statsGpuMs = servedStatsGpuMs
                    }
                } finally {
                    lock.lock()
                    try {
                        s.ownerPinnedY = null
                        s.ownerPinnedUv = null
                    } finally {
                        lock.unlock()
                    }
                }
                onServed((contentSig xor (gen * 0x9E3779B97F4A7C15UL.toLong())) and Long.MAX_VALUE)
                return true
            }

            val s = slot
            try {
                val fY = frontYCopy
                val fUv = frontUvCopy
                val stSnap = statsWordsSnap
                System.arraycopy(fY, 0, outYOrPacked, 0, yNeeded)
                if (uvNeeded > 0 && outUvPlane != null && fUv != null) {
                    System.arraycopy(fUv, 0, outUvPlane, 0, uvNeeded)
                }
                if (wantStats && stSnap != null && statsWords != null) {
                    System.arraycopy(stSnap, 0, statsWords, 0, LiveViewIspFusionRequest.STATS_OUTPUT_WORDS)
                    request.statsProduced = true
                    request.statsGpuMs = servedStatsGpuMs
                }
            } finally {
                lock.lock()
                try {
                    s.ownerPinnedY = null
                    s.ownerPinnedUv = null
                } finally {
                    lock.unlock()
                }
            }

            val isAnimated3d = (source is ProceduralOpticsSceneSource && source.hasRotation)
            val tickAdvanced = request.exposure.startTick != s.lastSubmittedTick
            val seqChanged = liveSeq >= 0L && liveSeq != s.lastSubmittedSeq
            val sigChanged = contentSig != s.lastSubmittedContentSig
            val needsDynamicRefresh = (opticsVer < 0L || isAnimated3d) && tickAdvanced && !s.jobInFlight && s.pendingJob == null
            if (seqChanged || sigChanged || needsDynamicRefresh) {
                val detachedReq = LiveViewIspFusionRequest(
                    exposure = request.exposure,
                    dstWidth = request.dstWidth,
                    dstHeight = request.dstHeight,
                    dstStrideBytes = request.dstStrideBytes,
                    outputFormat = request.outputFormat,
                    flags = request.flags,
                    offX = request.offX,
                    offY = request.offY,
                    fitW = request.fitW,
                    fitH = request.fitH,
                    gainR1024 = request.gainR1024,
                    gainG1024 = request.gainG1024,
                    gainB1024 = request.gainB1024,
                    yuvShift = request.yuvShift,
                    ccm = snapshotMatrix(request.ccm, ccmSig, isCcm = true),
                    yuvMat = snapshotMatrix(request.yuvMat, yuvSig, isCcm = false),
                    lutR = snapshotLut(request.lutR, lutRSig, 0),
                    lutG = snapshotLut(request.lutG, lutGSig, 1),
                    lutB = snapshotLut(request.lutB, lutBSig, 2),
                    peakingThreshold = request.peakingThreshold,
                    peakingHiY = request.peakingHiY,
                    peakingHiCb = request.peakingHiCb,
                    peakingHiCr = request.peakingHiCr,
                    statsRequest = if (wantStats) request.statsRequest else null,
                    outStatsWords = if (wantStats) IntArray(LiveViewIspFusionRequest.STATS_OUTPUT_WORDS) else null,
                    asyncAllowed = false,
                    colorPipelineSignature = request.colorPipelineSignature,
                )
                lock.lock()
                try {
                    if (!closed && s.lastSubmittedSource === source && s.lastSubmittedFilter === opticalFilter) {
                        s.lastSubmittedContentSig = contentSig
                        if (liveSeq >= 0L) s.lastSubmittedSeq = liveSeq
                        s.lastSubmittedTick = request.exposure.startTick
                        s.pendingJob = PendingFusedJob(detachedReq, readout, pose, frameIndex, contentSig, renderFn)
                        jobAvailable.signalAll()
                    }
                } finally {
                    lock.unlock()
                }
            }
            onServed((servedSig xor (servedGen * 0x9E3779B97F4A7C15UL.toLong())) and Long.MAX_VALUE)
            return true
        }

        private fun workerLoop() {
            while (true) {
                var chosenSlot: Slot? = null
                var job: PendingFusedJob? = null
                lock.lock()
                try {
                    while (!closed) {
                        for (s in slots) {
                            if (s.pendingJob != null) {
                                chosenSlot = s
                                job = s.pendingJob
                                s.pendingJob = null
                                s.jobInFlight = true
                                break
                            }
                        }
                        if (job != null) break
                        try {
                            jobAvailable.await()
                        } catch (_: InterruptedException) {
                            if (closed) return
                        }
                    }
                    if (closed) return
                } finally {
                    lock.unlock()
                }
                val s = chosenSlot ?: continue
                val curJob = job ?: continue
                try {
                    runCatching {
                        val yTarget: ByteArray
                        val uvTarget: ByteArray?
                        lock.lock()
                        try {
                            if (s.backY === s.ownerPinnedY || s.backY.size < s.yBytesNeeded) {
                                val sp = s.spareY
                                s.backY = if (sp != null && sp !== s.ownerPinnedY && sp.size >= s.yBytesNeeded) {
                                    s.spareY = null
                                    sp
                                } else {
                                    ByteArray(s.yBytesNeeded)
                                }
                            }
                            yTarget = s.backY
                            uvTarget = if (s.uvBytesNeeded > 0) {
                                if (s.backUv === s.ownerPinnedUv || s.backUv.size < s.uvBytesNeeded) {
                                    val sp = s.spareUv
                                    s.backUv = if (sp != null && sp !== s.ownerPinnedUv && sp.size >= s.uvBytesNeeded) {
                                        s.spareUv = null
                                        sp
                                    } else {
                                        ByteArray(s.uvBytesNeeded)
                                    }
                                }
                                s.backUv
                            } else {
                                null
                            }
                        } finally {
                            lock.unlock()
                        }
                        val ok = curJob.renderFn(curJob.request, yTarget, uvTarget, curJob.readout, curJob.pose, curJob.frameIndex)
                        if (!ok) return@runCatching
                        lock.lock()
                        try {
                            if (!closed) {
                                val oldFrontY = s.frontY
                                s.frontY = yTarget
                                if (oldFrontY === s.ownerPinnedY) {
                                    if (s.spareY == null) s.spareY = oldFrontY
                                } else {
                                    s.backY = oldFrontY
                                }
                                if (uvTarget != null) {
                                    val oldFrontUv = s.frontUv
                                    s.frontUv = uvTarget
                                    if (oldFrontUv === s.ownerPinnedUv) {
                                        if (s.spareUv == null) s.spareUv = oldFrontUv
                                    } else {
                                        s.backUv = oldFrontUv
                                    }
                                }
                                val jStats = curJob.request.outStatsWords
                                if (s.key.wantStats && curJob.request.statsProduced && jStats != null) {
                                    System.arraycopy(jStats, 0, s.frontStats, 0, LiveViewIspFusionRequest.STATS_OUTPUT_WORDS)
                                    s.frontStatsProduced = true
                                    s.frontStatsGpuMs = curJob.request.statsGpuMs
                                }
                                s.hasReady = true
                                s.generation++
                                s.frontContentSig = curJob.contentSig
                            }
                        } finally {
                            lock.unlock()
                        }
                    }
                } finally {
                    lock.lock()
                    try {
                        s.jobInFlight = false
                    } finally {
                        lock.unlock()
                    }
                }
            }
        }

        override fun close() {
            lock.lock()
            try {
                if (closed) return
                closed = true
                for (s in slots) {
                    s.pendingJob = null
                    s.jobInFlight = false
                    s.hasReady = false
                }
                slots.clear()
                jobAvailable.signalAll()
            } finally {
                lock.unlock()
            }
            thread.interrupt()
            runCatching { thread.join(1_000L) }
        }
    }

    companion object {
        /**
         * Unified zero-extra-copy radiance frame sampler bridging typed [SceneSource3D],
         * [SceneSource2D], and legacy external [LinearRgbFrameSource] backends.
         */
        fun sampleRadianceFrame(source: SceneSource, pose: CameraPose3D? = null): LinearRadianceFrame? = when (source) {
            is SceneSource3D -> source.renderForPose(pose ?: CameraPose3D.IDENTITY)
            is SceneSource2D -> source.samplePlanarRadiance()
            is LinearRgbFrameSource -> source.latestLinearRgbFrame().toRadianceFrame(
                sequence = (source as? LiveStreamSceneSource)?.latestFrameSequence ?: 1L,
            )
            else -> null
        }

        fun mixSpatialSequence(baseSeq: Long, filterRev: Long): Long {
            if (baseSeq <= 0L) return 0L
            val mixed = (baseSeq * 0x9E3779B97F4A7C15UL.toLong()) xor (filterRev * 0xBF58476D1CE4E5B9UL.toLong())
            val pos = mixed and Long.MAX_VALUE
            return if (pos == 0L) 1L else pos
        }
        const val SENSOR_WIDTH = 1024
        const val SENSOR_HEIGHT = 576
        const val SENSOR_BIT_DEPTH = 16
        const val FRAME_BYTES = SENSOR_WIDTH * SENSOR_HEIGHT * 2
        const val WARMUP_DURATION_NANOS = 1000L
        const val WARMUP_ISO = 100
        val WARMUP_DEFAULT_LENS = LensParameters("GF45-100mmF4 R LM OIS WR", 45.0, 4.0, 2.5, 0.91, -0.02)
        val SENSOR_GEOMETRY = SensorGeometry(
            width = SENSOR_WIDTH,
            height = SENSOR_HEIGHT,
            bitDepth = SENSOR_BIT_DEPTH,
            bayer = BayerPattern.RGGB,
            pitchMicrometres = 3.76,
        )
        val SNAPSHOT_KEYS_V1 = setOf("schema", "componentId", "scalarValues")
        val SNAPSHOT_KEYS = setOf("schema", "componentId", "scalarValues", "framesExposed", "exhausted")
        val SOURCE_SETTING_KEYS = setOf("sourceKind", "sourceFile", "loop")
        val DEFECT_SETTING_KEYS = setOf(
            "cmosDefectEnabled",
            "cmosDefectConfigPath",
            "cmosDefectSeed",
            "cmosDefectHotCount",
            "cmosDefectDeadCount",
            "cmosDefectStuckCount",
            "cmosDefectAvoidPdaf",
        )
        const val SYS_PROP_DEFECT_CONFIG = "fuji.cmos.defectConfig"
        const val SYS_PROP_DEFECT_ENABLED = "fuji.cmos.defectEnabled"

        /** Realistic GFX100S Bank 14 factory DPC table counts (`top = 61,900 + bot = 61,794 = 123,694`). */
        const val BANK14_STOCK_DPC_TOP_COUNT = 61_900
        const val BANK14_STOCK_DPC_BOT_COUNT = 61_794
        const val BANK14_STOCK_DPC_TOTAL_COUNT = BANK14_STOCK_DPC_TOP_COUNT + BANK14_STOCK_DPC_BOT_COUNT
        const val BANK14_STOCK_DPC_PROFILE = "bank14-stock-123694-v1"
        const val BANK14_STOCK_DPC_DEFAULT_SEED = 0x42414E4B3134L

        /**
         * Seeds a realistic GFX100S Bank 14 factory Defect Pixel Correction (DPC) table with
         * `123,694` unique photosites (`top = 61,900` in rows `0..4367` + `bot = 61,794` in rows
         * `4368..8735`) when requested by a silicon-parity profile, preserving `EMPTY` defaults
         * for unit tests that expect 0 defects.
         */
        @JvmStatic
        @JvmOverloads
        fun buildBank14StockDpcConfig(
            seed: Long = BANK14_STOCK_DPC_DEFAULT_SEED,
            enabled: Boolean = true,
            avoidPdaf: Boolean = true,
        ): CmosDefectConfig {
            val w = CmosDefectConfig.DEFAULT_SENSOR_WIDTH
            val h = CmosDefectConfig.DEFAULT_SENSOR_HEIGHT
            val splitRow = h / 2 // 4368
            val total = BANK14_STOCK_DPC_TOTAL_COUNT
            val out = ArrayList<CmosDefectPixel>(total)
            // Primitive open-addressed coordinate table (power-of-two capacity 262,144) for zero-box generation.
            val cap = 1 shl 18
            val mask = cap - 1
            val table = LongArray(cap)
            var state = seed
            fun nextLong(): Long {
                state += -7046029254386353131L
                var z = state
                z = (z xor (z ushr 30)) * -4658895280553007687L
                z = (z xor (z ushr 27)) * -7723592293110705685L
                return z xor (z ushr 31)
            }
            fun nextBound(bound: Int): Int = ((nextLong() ushr 1) % bound.toLong()).toInt()
            fun insertCoord(x: Int, y: Int): Boolean {
                val key = ((y.toLong() + 1L) shl 32) or (x.toLong() and 0xFFFF_FFFFL)
                var slot = ((key xor (key ushr 33)) * -49064778989728563L).toInt() and mask
                while (true) {
                    val cur = table[slot]
                    if (cur == 0L) {
                        table[slot] = key
                        return true
                    }
                    if (cur == key) return false
                    slot = (slot + 1) and mask
                }
            }
            fun seedHalf(count: Int, yStart: Int, ySpan: Int) {
                var emitted = 0
                while (emitted < count) {
                    val x = nextBound(w)
                    val y = yStart + nextBound(ySpan)
                    if (avoidPdaf && CmosDefectConfig.isPdafSite(x, y)) continue
                    if (!insertCoord(x, y)) continue
                    val roll = nextBound(100)
                    val type: CmosDefectType
                    val dn: Int
                    when {
                        roll < 75 -> {
                            type = CmosDefectType.HOT
                            dn = 8000 + nextBound(8384)
                        }
                        roll < 92 -> {
                            type = CmosDefectType.DEAD
                            dn = nextBound(257)
                        }
                        else -> {
                            type = CmosDefectType.STUCK
                            dn = 1024 + nextBound(14337)
                        }
                    }
                    out.add(CmosDefectPixel(x, y, type, dn))
                    emitted++
                }
            }
            seedHalf(BANK14_STOCK_DPC_TOP_COUNT, 0, splitRow)
            seedHalf(BANK14_STOCK_DPC_BOT_COUNT, splitRow, h - splitRow)
            out.sortWith(compareBy<CmosDefectPixel> { it.y }.thenBy { it.x })
            return CmosDefectConfig(
                version = CmosDefectConfig.CURRENT_VERSION,
                enabled = enabled,
                seed = seed,
                sensorWidth = w,
                sensorHeight = h,
                bitDepth = CmosDefectConfig.DEFAULT_BIT_DEPTH,
                avoidPdaf = avoidPdaf,
                defects = out,
            )
        }

        @JvmStatic
        @JvmOverloads
        fun buildBank14StockDpcModel(
            seed: Long = BANK14_STOCK_DPC_DEFAULT_SEED,
            avoidPdaf: Boolean = true,
        ): CmosDefectModel = buildBank14StockDpcConfig(seed = seed, enabled = true, avoidPdaf = avoidPdaf).compile()

        fun normalizeInitialConfig(settings: List<Setting>, supplied: Map<String, Any>): Map<String, Any> {
            val merged = LinkedHashMap<String, Any>(settings.size)
            for (s in settings) {
                merged[s.key] = s.default
            }
            for ((k, v) in supplied) {
                merged[k] = v
            }
            if ("cmosDefectConfigPath" !in supplied) {
                val propPath = System.getProperty(SYS_PROP_DEFECT_CONFIG)?.trim().orEmpty()
                if (propPath.isNotEmpty()) {
                    merged["cmosDefectConfigPath"] = propPath
                }
            }
            if ("cmosDefectEnabled" !in supplied) {
                val propEnabled = System.getProperty(SYS_PROP_DEFECT_ENABLED)?.trim()?.lowercase().orEmpty()
                if (propEnabled == "true" || propEnabled == "false") {
                    merged["cmosDefectEnabled"] = (propEnabled == "true")
                }
            }
            return merged
        }

        fun exactLong(value: Any?, field: String): Long = when (value) {
            is Byte, is Short, is Int, is Long -> (value as Number).toLong()
            is java.math.BigInteger -> {
                require(value.bitLength() <= 63) { "$field out of Long range" }
                value.toLong()
            }
            is java.math.BigDecimal -> try {
                value.longValueExact()
            } catch (exception: ArithmeticException) {
                throw IllegalArgumentException("$field requires exact integer", exception)
            }
            is Number -> {
                val decimal = value.toDouble()
                require(
                    decimal.isFinite() &&
                        decimal % 1.0 == 0.0 &&
                        decimal >= Long.MIN_VALUE.toDouble() &&
                        decimal < 9223372036854775808.0
                ) { "$field requires exact integer" }
                decimal.toLong()
            }
            else -> throw IllegalArgumentException("$field requires integer")
        }

        fun exactInt(value: Any?, field: String): Int {
            val number = exactLong(value, field)
            require(number in Int.MIN_VALUE.toLong()..Int.MAX_VALUE.toLong()) { "$field out of Int range" }
            return number.toInt()
        }
    }
}

// 54 MHz virtual clock. Dividing first keeps the conversion exact beyond a few minutes of uptime.
internal fun cameraNanos(tick: Long): Long =
    tick / 54_000_000L * 1_000_000_000L + tick % 54_000_000L * 1_000L / 54L

// A camera tick at a 60 Hz edge converts to the integer nanosecond containing that edge.
// Splitting off whole seconds keeps every intermediate in range for long-running clocks.
internal fun cameraAnimationFrame(elapsedNanos: Long): Long {
    val withinSecond = elapsedNanos % 1_000_000_000L
    return elapsedNanos / 1_000_000_000L * 60L + ((withinSecond + 1L) * 60L - 1L) / 1_000_000_000L
}
