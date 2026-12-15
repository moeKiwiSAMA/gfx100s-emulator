package com.github.nyabanban.fuji.emulator.components.vglib

import com.github.nyabanban.fuji.emulator.api.*
import java.lang.invoke.MethodHandle
import java.lang.invoke.MethodHandles
import java.lang.invoke.MethodType
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.Base64
import java.util.logging.Logger

/**
 * Behavioural LCD-controller bank selected explicitly for display bring-up.
 * Words are retained; after the firmware's WRITE4(0) to word0 its bit0 poll reads 1.
 * That completion law comes from the consumer loop at 12645C0 and is HYPOTHESIS, not measured silicon.
 *
 * Optional hardware power/clock-gating (used for EVF `LCDC0` at `0xFFF7A000..0xFFF7AFFF`):
 * when `initiallyPowered = false`, accesses before `LCDC0` is powered/ungated (either via firmware
 * reset/enable writes `+0x000 = 0` / `+0x004 bit0 = 1` or via [LcdcPowerGatePort]) increment
 * `unclockedAccessCount` and enforce `unclockedAccessPolicy` (`"warn"` | `"refuse"` | `"abort"`).
 */
internal class LcdcFunctional(
    private val context: ComponentContext,
    val instance: Int,
    private val scanout: LcdcFirstScanout? = null,
    private val initiallyPowered: Boolean = true,
    private val unclockedAccessPolicy: String = POLICY_WARN,
    private val softResetClearsRegisters: Boolean = false,
) : MmioDevice {
    override val clockOrder = 90
    override val clockIndex = instance
    val port get() = port(instance)
    private val words = LongArray(WORDS)
    private val readCounts = LongArray(WORDS)
    private val writeCounts = LongArray(WORDS)
    private var resetWrites = 0L
    private var resetPolls = 0L
    private var resetCompleted = false
    private var powered: Boolean = initiallyPowered
    private var clocked: Boolean = initiallyPowered
    private var unclockedAccessCount = 0L
    private var lastUnclockedOffset: Long? = null
    private var lastUnclockedWrite: Boolean? = null
    private var warnedUnclocked = false
    private var explicitPll0Clk9: Long? = null
    private var pll0Clk9LookupDone = false
    private var pll0Clk9Handle: MethodHandle? = null
    private var softResetClearedCount = 0L

    /**
     * Evaluates real-silicon `PLL0 CLK9` (`0xFF701448`) gating for `LCDC1` VSYNC:
     * - `0x101` (illegal 600 MHz EVF overclock) stalls LCDC1 VSYNC (`vsyncStalled = true`)
     * - `0x102` (FW 2.13 400 MHz) or any other valid value runs normal VSYNC (`vsyncStalled = false`)
     */
    internal fun currentPll0Clk9(): Long? {
        explicitPll0Clk9?.let { return it }
        if (instance != 1) return null
        if (!pll0Clk9LookupDone) {
            pll0Clk9LookupDone = true
            val grp2 = context.ports.find("soc-configuration.group2", MmioDevice::class.java)
            if (grp2 != null) {
                pll0Clk9Handle = runCatching {
                    MethodHandles.publicLookup()
                        .findVirtual(grp2.javaClass, "appliedPll0Clk9", MethodType.methodType(Long::class.javaPrimitiveType))
                        .bindTo(grp2)
                }.getOrNull()
            }
        }
        val mh = pll0Clk9Handle ?: return null
        return runCatching { mh.invokeExact() as Long }.getOrNull()
    }

    internal fun setPll0Clk9Override(value: Long?) {
        explicitPll0Clk9 = value
    }

    internal fun isVsyncStalled(): Boolean =
        instance == 1 && currentPll0Clk9() == PLL0_CLK9_ILLEGAL_600MHZ

    // First accesses only; counts above stay complete. No per-access allocation.
    private val logOffsets = IntArray(LOG)
    private val logValues = LongArray(LOG)
    private val logTicks = LongArray(LOG)
    private val logPcs = LongArray(LOG) { -1 }
    private val logCores = IntArray(LOG) { -1 }
    private val logWrites = BooleanArray(LOG)
    private var logged = 0
    private var observed = 0L

    // Relaxed-mode native MMIO RW mirrors (64-word chunks covering 0x000..0x7FF on LCDC1, 0x000..0x6FF on LCDC0).
    // Trigger/control offsets (+0x000 reset/poll, +0x004 run/stop, +0x014 EVF/LCD route, +0x600 commit) stay
    // non-writable so they always upcall Java; all other passive registers write lock-free in C++.
    private val mirrorBankCount: Int = if (instance == 1) LCDC1_MIRROR_BANKS else LCDC0_MIRROR_BANKS
    private val mirrorHandles = arrayOfNulls<MmioMirrorHandle>(mirrorBankCount)
    private var mirrorAttachedCount: Int = 0
    private var mirrorActive: Boolean = false

    private val allowNativeRwMirror: Boolean =
        scanout == null || scanout.profile == LcdcFirstScanout.PIC_YUV_OSD0

    internal fun describeMmioMirrorWindows(): List<MmioMirrorWindowSpec> {
        if (!allowNativeRwMirror) return emptyList()
        return List(mirrorBankCount) { bank ->
            val baseOff = bank.toLong() * MIRROR_BANK_BYTES
            MmioMirrorWindowSpec(
                portName = port,
                windowSize = MIRROR_BANK_BYTES,
                slots = List(MIRROR_BANK_WORDS) { slot -> MmioMirrorSlotSpec(slot.toLong() * 4L, 4) },
                addressOffset = baseOff,
                writableMask = 0L,
            )
        }
    }

    internal fun attachMmioMirror(handle: MmioMirrorHandle) {
        val bank = (handle.spec.addressOffset / MIRROR_BANK_BYTES).toInt()
        if (bank !in 0 until mirrorBankCount) return
        if (mirrorHandles[bank] == null) mirrorAttachedCount++
        mirrorHandles[bank] = handle
        populateMirrorBank(bank, handle)
        refreshMirrorMasks()
    }

    internal fun detachMmioMirrors() {
        syncDirtyMirrors()
        for (bank in 0 until mirrorBankCount) {
            mirrorHandles[bank]?.invalidateAll()
            mirrorHandles[bank] = null
        }
        mirrorAttachedCount = 0
        mirrorActive = false
    }

    private fun mirrorValidMaskForBank(bank: Int): Long = when (bank) {
        0 -> -1L and 1L.inv() // exclude +0x000 reset/poll from native reads
        else -> -1L
    }

    private fun mirrorWritableMaskForBank(bank: Int): Long = when (bank) {
        0 -> -1L and ((1L shl 0) or (1L shl 1) or (1L shl 5)).inv() // exclude +0x000, +0x004, +0x014
        6 -> -1L and 1L.inv() // exclude +0x600 commit trigger
        else -> -1L
    }

    private fun populateMirrorBank(bank: Int, handle: MmioMirrorHandle) {
        val baseWord = bank * MIRROR_BANK_WORDS
        for (slot in 0 until MIRROR_BANK_WORDS) {
            handle.writeSlotRaw(slot, words[baseWord + slot].toInt())
        }
    }

    private fun shouldActivateMirror(): Boolean =
        allowNativeRwMirror && mirrorAttachedCount > 0 && !isGatedOff() && resetCompleted && logged >= LOG

    private fun refreshMirrorMasks() {
        if (mirrorAttachedCount == 0) {
            mirrorActive = false
            return
        }
        val enable = shouldActivateMirror()
        if (enable == mirrorActive) return
        mirrorActive = enable
        for (bank in 0 until mirrorBankCount) {
            val handle = mirrorHandles[bank] ?: continue
            if (enable) {
                populateMirrorBank(bank, handle)
                handle.consumeDirtyMask()
                handle.setValidMask(mirrorValidMaskForBank(bank))
                handle.setWritableMask(mirrorWritableMaskForBank(bank))
            } else {
                handle.invalidateAll()
            }
        }
    }

    internal fun syncDirtyMirrors() {
        if (!mirrorActive) return
        for (bank in 0 until mirrorBankCount) {
            val handle = mirrorHandles[bank] ?: continue
            var dirty = handle.consumeDirtyMask()
            if (dirty == 0L) continue
            val baseWord = bank * MIRROR_BANK_WORDS
            while (dirty != 0L) {
                val slot = java.lang.Long.numberOfTrailingZeros(dirty)
                dirty = dirty and (dirty - 1L)
                val wordIdx = baseWord + slot
                words[wordIdx] = handle.readSlot(slot).toLong() and 0xffffffffL
                writeCounts[wordIdx]++
                observed++
            }
        }
    }

    private fun publishMirrorWord(wordIdx: Int, value: Long) {
        if (mirrorAttachedCount == 0) return
        val bank = wordIdx ushr 6
        if (bank >= mirrorBankCount) return
        val handle = mirrorHandles[bank] ?: return
        handle.writeSlotRaw(wordIdx and 63, value.toInt())
    }

    init {
        require(instance in 0..1) { "LCD controller instance outside 0..1" }
        require(unclockedAccessPolicy in VALID_POLICIES) { "Unsupported LCDC unclockedAccessPolicy: $unclockedAccessPolicy" }
    }

    internal fun setPowerClock(nextPowered: Boolean, nextClocked: Boolean = nextPowered) {
        syncDirtyMirrors()
        powered = nextPowered
        clocked = nextClocked
        refreshMirrorMasks()
    }

    internal fun layerOutputState(): LcdcLayerOutputState {
        syncDirtyMirrors()
        val reg008 = words[0x008 / 4]
        val reg030 = words[0x030 / 4]
        return LcdcLayerOutputState(
            reg008 = reg008,
            reg030 = reg030,
            activeOutputGate = (reg008 and LcdcFirstScanout.LAYER_EN_ACTIVE_GATE) != 0L,
            osd0Enabled = (reg008 and LcdcFirstScanout.LAYER_EN_OSD0) != 0L,
            pic0Enabled = (reg008 and LcdcFirstScanout.LAYER_EN_PIC0) != 0L,
            pic1Enabled = (reg008 and LcdcFirstScanout.LAYER_EN_PIC1) != 0L,
            osd0Mode = LcdcFirstScanout.classifyOsd0Mode(reg030),
            outputActive = scanout?.outputActive ?: false,
            blankReason = scanout?.blankReason,
            activeGateBlankCount = scanout?.activeGateBlankCount ?: 0L,
        )
    }

    internal fun powerGateState(): LcdcPowerGateState = LcdcPowerGateState(
        instance = instance,
        powered = powered,
        clocked = clocked,
        policy = unclockedAccessPolicy,
        unclockedAccessCount = unclockedAccessCount,
        lastUnclockedOffset = lastUnclockedOffset,
        lastUnclockedWrite = lastUnclockedWrite,
    )

    private fun isGatedOff(): Boolean = !powered || !clocked

    private fun enforcePowerClockGate(offset: Long, write: Boolean) {
        if (!isGatedOff()) return
        if (unclockedAccessCount < Long.MAX_VALUE) unclockedAccessCount++
        lastUnclockedOffset = offset
        lastUnclockedWrite = write
        val baseHex = if (instance == 0) "0xfff7a000" else "0xfffa9000"
        val dir = if (write) "write" else "read"
        when (unclockedAccessPolicy) {
            POLICY_ABORT -> throw PeripheralBusAbortException(
                peripheralId = "soc-vglib-init.lcdc$instance",
                offset = offset,
                write = write,
                dfsr = if (write) 0x808L else 0x008L,
                message = "AXI External Data Abort: LCDC$instance ($baseHex) power/clock-gated $dir at +0x${offset.toString(16)}",
            )
            POLICY_REFUSE -> throw IllegalStateException(
                "LCDC$instance ($baseHex) power/clock-gated $dir refused at +0x${offset.toString(16)}",
            )
            else -> {
                if (!warnedUnclocked) {
                    warnedUnclocked = true
                    LOGGER.warning("[LCDC$instance/POWER-GATE] Unclocked $dir at $baseHex+0x${offset.toString(16)} (powered=$powered, clocked=$clocked)")
                }
            }
        }
    }

    private fun index(offset: Long, size: Int): Int {
        require(size == 4 && offset >= 0 && offset % 4 == 0L && offset < SIZE) { "LCD functional bank requires an exact aligned word" }
        return (offset / 4).toInt()
    }

    // Validation and observation happen before any mutation, so a refused access leaves the bank unchanged.
    private fun observe(index: Int, write: Boolean, value: Long) {
        val record = logged < LOG
        val tick = if (record) context.clock.ticks() else 0L
        require(tick >= 0) { "invalid LCD functional clock" }
        val location = if (record) context.ports.find("cpu.execution-location", ExecutionLocationSource::class.java)?.current() else null
        if (write) scanout?.write(index * 4L, value, words, writeCounts)
        observed++
        if (!record) return
        logOffsets[logged] = index * 4
        logValues[logged] = value
        logTicks[logged] = tick
        logWrites[logged] = write
        logCores[logged] = location?.core ?: -1
        logPcs[logged] = location?.pcVirtual ?: -1
        logged++
    }

    override fun read(offset: Long, size: Int): Long {
        syncDirtyMirrors()
        val i = index(offset, size)
        enforcePowerClockGate(offset, write = false)
        val poll = i == 0 && resetCompleted
        val value = if (poll) words[0] or 1L else words[i]
        // The completion poll may repeat; only its first observation needs a coordinate.
        if (!poll || resetPolls == 0L) observe(i, false, value) else observed++
        if (poll) resetPolls++
        readCounts[i]++
        if (!mirrorActive && logged >= LOG) refreshMirrorMasks()
        return value
    }

    override fun write(offset: Long, size: Int, value: Long) {
        syncDirtyMirrors()
        val i = index(offset, size)
        require(value in 0..0xffffffffL) { "LCD functional word exceeds u32" }
        // Firmware EVF/LCDC initialization (word0 reset write 0 or +0x004 Run enable bit 0) ungates LCDC0.
        if (isGatedOff() && ((i == 0 && value == 0L) || (i == 1 && (value and 1L) != 0L))) {
            powered = true
            clocked = true
        } else {
            enforcePowerClockGate(offset, write = true)
        }
        observe(i, true, value)
        if (i == 0 && value == 0L) {
            resetWrites++
            resetCompleted = true
            if (softResetClearsRegisters && instance == 1) {
                // Real GFX100S silicon: LCDC1 +0x000=0 soft-reset zeroes +0x028, +0x02C, +0x030..+0x060, +0x160..+0x17C
                for (off in SOFT_RESET_ZERO_OFFSETS) {
                    val idx = off ushr 2
                    words[idx] = 0L
                    publishMirrorWord(idx, 0L)
                }
                softResetClearedCount++
            }
        }
        words[i] = value
        writeCounts[i]++
        publishMirrorWord(i, value)
        if (!mirrorActive) refreshMirrorMasks()
    }

    fun state(): Map<String, Any?> {
        syncDirtyMirrors()
        return mapOf(
        "profile" to PROFILE,
        "instance" to instance,
        "port" to port,
        "confidence" to "HYPOTHESIS",
        "sizeBytes" to SIZE,
        "powered" to powered,
        "clocked" to clocked,
        "unclockedAccessPolicy" to unclockedAccessPolicy,
        "unclockedAccessCount" to unclockedAccessCount,
        "resetWrites" to resetWrites,
        "resetPolls" to resetPolls,
        "resetCompleted" to resetCompleted,
        "vsyncStalled" to isVsyncStalled(),
        "observedAccesses" to observed,
        "transactionCapacity" to LOG,
        "transactionCount" to logged,
        "eventLogTruncated" to (observed > logged),
        "touchedWords" to (0 until WORDS).filter { readCounts[it] != 0L || writeCounts[it] != 0L }.map {
            mapOf("offset" to it * 4, "value" to words[it], "reads" to readCounts[it], "writes" to writeCounts[it])
        },
        "transactions" to (0 until logged).map {
            mapOf(
                "offset" to logOffsets[it],
                "direction" to if (logWrites[it]) "write" else "read",
                "size" to 4,
                "value" to logValues[it],
                "tick" to logTicks[it],
                "core" to logCores[it].takeIf { c -> c >= 0 },
                "pcVirtual" to logPcs[it].takeIf { p -> p >= 0 },
            )
        },
        "scope" to "Retained words with zero initial content and word0 bit0 reading 1 after a guest WRITE4(0). Initial values, retention, power/clock gate policy, and completion bit are HYPOTHESIS from consumer code and real-silicon observations.",
    )
    }

    internal fun saveSnapshotState(): Map<String, Any> {
        syncDirtyMirrors()
        val touchedIndices = (0 until WORDS).filter { wordIndex ->
            words[wordIndex] != 0L || readCounts[wordIndex] != 0L || writeCounts[wordIndex] != 0L
        }
        val touchedBuffer = ByteBuffer.allocate(touchedIndices.size * 24).order(ByteOrder.LITTLE_ENDIAN)
        for (wordIndex in touchedIndices) {
            touchedBuffer.putInt(wordIndex)
            touchedBuffer.putInt(words[wordIndex].toInt())
            touchedBuffer.putLong(readCounts[wordIndex])
            touchedBuffer.putLong(writeCounts[wordIndex])
        }
        val logBuffer = ByteBuffer.allocate(logged * 29).order(ByteOrder.LITTLE_ENDIAN)
        for (entryIndex in 0 until logged) {
            logBuffer.putInt(logOffsets[entryIndex])
            logBuffer.put(if (logWrites[entryIndex]) 1.toByte() else 0.toByte())
            logBuffer.putInt(logValues[entryIndex].toInt())
            logBuffer.putLong(logTicks[entryIndex])
            logBuffer.putInt(logCores[entryIndex])
            logBuffer.putLong(logPcs[entryIndex])
        }
        val out = linkedMapOf<String, Any>(
            "instance" to instance,
            "resetWrites" to resetWrites,
            "resetPolls" to resetPolls,
            "resetCompleted" to resetCompleted,
            "observedAccesses" to observed,
            "loggedCount" to logged,
            "touchedWordsBase64" to Base64.getEncoder().encodeToString(touchedBuffer.array()),
            "loggedBase64" to Base64.getEncoder().encodeToString(logBuffer.array()),
        )
        if (!initiallyPowered || unclockedAccessPolicy != POLICY_WARN || !powered || !clocked || unclockedAccessCount > 0L) {
            val gate = linkedMapOf<String, Any>(
                "powered" to powered,
                "clocked" to clocked,
                "unclockedAccessCount" to unclockedAccessCount,
            )
            lastUnclockedOffset?.let { gate["lastUnclockedOffset"] = it }
            lastUnclockedWrite?.let { gate["lastUnclockedWrite"] = it }
            out["powerGate"] = gate
        }
        return out
    }

    internal fun parseSnapshotState(raw: Any?): VglibSnapshotCodec.ParsedLcdcFunctionalState {
        val map = VglibSnapshotCodec.requireMap(raw, "lcdcFunctional[$instance]")
        val baseKeys = setOf(
            "instance", "resetWrites", "resetPolls", "resetCompleted",
            "observedAccesses", "loggedCount", "touchedWordsBase64", "loggedBase64",
        )
        require(map.keys - "powerGate" == baseKeys) { "Unexpected keys in lcdcFunctional[$instance] snapshot" }
        require(VglibSnapshotCodec.requireInt(map["instance"], "instance", 0..1) == instance) {
            "LCD functional bank instance mismatch"
        }
        val nextResetWrites = VglibSnapshotCodec.requireLong(map["resetWrites"], "resetWrites")
        require(nextResetWrites >= 0L) { "Negative resetWrites in LCD functional bank" }
        val nextResetPolls = VglibSnapshotCodec.requireLong(map["resetPolls"], "resetPolls")
        require(nextResetPolls >= 0L) { "Negative resetPolls in LCD functional bank" }
        val nextResetCompleted = VglibSnapshotCodec.requireBoolean(map["resetCompleted"], "resetCompleted")
        require(nextResetCompleted == (nextResetWrites > 0L)) { "LCD resetCompleted disagrees with resetWrites" }
        if (!nextResetCompleted) {
            require(nextResetPolls == 0L) { "LCD resetPolls cannot be non-zero before reset completion" }
        }
        val nextObserved = VglibSnapshotCodec.requireLong(map["observedAccesses"], "observedAccesses")
        require(nextObserved >= 0L) { "Negative observedAccesses in LCD functional bank" }
        val nextLogged = VglibSnapshotCodec.requireInt(map["loggedCount"], "loggedCount", 0..LOG)
        require(nextLogged.toLong() <= nextObserved) { "LCD loggedCount exceeds observedAccesses" }

        val touchedBytes = Base64.getDecoder().decode(VglibSnapshotCodec.requireString(map["touchedWordsBase64"], "touchedWordsBase64"))
        require(touchedBytes.size % 24 == 0 && touchedBytes.size / 24 <= WORDS) { "Invalid touchedWordsBase64 byte length" }
        val touchedBuffer = ByteBuffer.wrap(touchedBytes).order(ByteOrder.LITTLE_ENDIAN)
        val nextWords = LongArray(WORDS)
        val nextReadCounts = LongArray(WORDS)
        val nextWriteCounts = LongArray(WORDS)
        var previousWordIndex = -1
        var totalAccesses = 0L
        repeat(touchedBytes.size / 24) {
            val wordIndex = touchedBuffer.getInt()
            require(wordIndex in 0 until WORDS && wordIndex > previousWordIndex) {
                "Out-of-order or out-of-range wordIndex in touchedWordsBase64"
            }
            previousWordIndex = wordIndex
            val wordValue = touchedBuffer.getInt().toLong() and 0xffffffffL
            val reads = touchedBuffer.getLong()
            val writes = touchedBuffer.getLong()
            require(reads >= 0L && writes >= 0L && (reads > 0L || writes > 0L)) {
                "Invalid read/write counts in touchedWordsBase64"
            }
            if (writes == 0L) {
                require(wordValue == 0L) { "Untouched LCD word cannot carry non-zero retained value" }
            }
            nextWords[wordIndex] = wordValue
            nextReadCounts[wordIndex] = reads
            nextWriteCounts[wordIndex] = writes
            totalAccesses = try {
                Math.addExact(totalAccesses, Math.addExact(reads, writes))
            } catch (overflow: ArithmeticException) {
                throw IllegalArgumentException("Overflow summing LCD word access counts", overflow)
            }
        }
        require(totalAccesses == nextObserved) { "LCD observedAccesses disagrees with per-word read/write totals" }
        require(nextResetWrites <= nextWriteCounts[0] && nextResetPolls <= nextReadCounts[0]) {
            "LCD word0 reset counters exceed word0 read/write totals"
        }

        val logBytes = Base64.getDecoder().decode(VglibSnapshotCodec.requireString(map["loggedBase64"], "loggedBase64"))
        require(logBytes.size == nextLogged * 29) { "Invalid loggedBase64 byte length" }
        val logBuffer = ByteBuffer.wrap(logBytes).order(ByteOrder.LITTLE_ENDIAN)
        val nextLogOffsets = IntArray(LOG)
        val nextLogWrites = BooleanArray(LOG)
        val nextLogValues = LongArray(LOG)
        val nextLogTicks = LongArray(LOG)
        val nextLogCores = IntArray(LOG) { -1 }
        val nextLogPcs = LongArray(LOG) { -1L }
        for (entryIndex in 0 until nextLogged) {
            val offset = logBuffer.getInt()
            require(offset in 0 until SIZE.toInt() && offset % 4 == 0) { "Invalid offset in LCD log" }
            val directionFlag = logBuffer.get().toInt()
            require(directionFlag == 0 || directionFlag == 1) { "Invalid direction byte in LCD log" }
            val wordValue = logBuffer.getInt().toLong() and 0xffffffffL
            val tick = logBuffer.getLong()
            val core = logBuffer.getInt()
            val pcVirtual = logBuffer.getLong()
            require(tick >= 0L && core >= -1 && pcVirtual >= -1L) { "Invalid coordinate in LCD log" }
            nextLogOffsets[entryIndex] = offset
            nextLogWrites[entryIndex] = directionFlag == 1
            nextLogValues[entryIndex] = wordValue
            nextLogTicks[entryIndex] = tick
            nextLogCores[entryIndex] = core
            nextLogPcs[entryIndex] = pcVirtual
        }

        var nextPowered: Boolean? = null
        var nextClocked: Boolean? = null
        var nextUnclockedCount = 0L
        var nextLastOff: Long? = null
        var nextLastWrite: Boolean? = null
        if ("powerGate" in map) {
            val pg = VglibSnapshotCodec.requireMap(map["powerGate"], "lcdcFunctional[$instance].powerGate")
            require(pg.keys - setOf("lastUnclockedOffset", "lastUnclockedWrite") == setOf("powered", "clocked", "unclockedAccessCount")) {
                "Unexpected keys in LCDC powerGate snapshot"
            }
            nextPowered = VglibSnapshotCodec.requireBoolean(pg["powered"], "powerGate.powered")
            nextClocked = VglibSnapshotCodec.requireBoolean(pg["clocked"], "powerGate.clocked")
            nextUnclockedCount = VglibSnapshotCodec.requireLong(pg["unclockedAccessCount"], "powerGate.unclockedAccessCount")
            require(nextUnclockedCount >= 0L) { "Negative unclockedAccessCount in LCDC powerGate" }
            pg["lastUnclockedOffset"]?.let {
                val off = VglibSnapshotCodec.requireLong(it, "powerGate.lastUnclockedOffset")
                require(off in 0L until SIZE && off % 4L == 0L) { "Invalid lastUnclockedOffset in LCDC powerGate" }
                nextLastOff = off
            }
            pg["lastUnclockedWrite"]?.let {
                nextLastWrite = VglibSnapshotCodec.requireBoolean(it, "powerGate.lastUnclockedWrite")
            }
        }
        return VglibSnapshotCodec.ParsedLcdcFunctionalState(
            instance = instance,
            words = nextWords,
            readCounts = nextReadCounts,
            writeCounts = nextWriteCounts,
            resetWrites = nextResetWrites,
            resetPolls = nextResetPolls,
            resetCompleted = nextResetCompleted,
            observed = nextObserved,
            logged = nextLogged,
            logOffsets = nextLogOffsets,
            logWrites = nextLogWrites,
            logValues = nextLogValues,
            logTicks = nextLogTicks,
            logCores = nextLogCores,
            logPcs = nextLogPcs,
            powered = nextPowered,
            clocked = nextClocked,
            unclockedAccessCount = nextUnclockedCount,
            lastUnclockedOffset = nextLastOff,
            lastUnclockedWrite = nextLastWrite,
        )
    }

    internal fun applySnapshotState(parsed: VglibSnapshotCodec.ParsedLcdcFunctionalState) {
        parsed.words.copyInto(words)
        parsed.readCounts.copyInto(readCounts)
        parsed.writeCounts.copyInto(writeCounts)
        resetWrites = parsed.resetWrites
        resetPolls = parsed.resetPolls
        resetCompleted = parsed.resetCompleted
        observed = parsed.observed
        logged = parsed.logged
        parsed.logOffsets.copyInto(logOffsets)
        parsed.logWrites.copyInto(logWrites)
        parsed.logValues.copyInto(logValues)
        parsed.logTicks.copyInto(logTicks)
        parsed.logCores.copyInto(logCores)
        parsed.logPcs.copyInto(logPcs)
        powered = parsed.powered ?: (initiallyPowered || parsed.resetCompleted)
        clocked = parsed.clocked ?: (initiallyPowered || parsed.resetCompleted)
        unclockedAccessCount = parsed.unclockedAccessCount
        lastUnclockedOffset = parsed.lastUnclockedOffset
        lastUnclockedWrite = parsed.lastUnclockedWrite
        warnedUnclocked = false
        syncMirrorsAfterRestore()
    }

    internal fun resetState() {
        words.fill(0L)
        readCounts.fill(0L)
        writeCounts.fill(0L)
        resetWrites = 0L
        resetPolls = 0L
        resetCompleted = false
        observed = 0L
        logged = 0
        logOffsets.fill(0)
        logWrites.fill(false)
        logValues.fill(0L)
        logTicks.fill(0L)
        logCores.fill(-1)
        logPcs.fill(-1L)
        powered = initiallyPowered
        clocked = initiallyPowered
        unclockedAccessCount = 0L
        lastUnclockedOffset = null
        lastUnclockedWrite = null
        warnedUnclocked = false
        syncMirrorsAfterRestore()
    }

    private fun syncMirrorsAfterRestore() {
        if (mirrorAttachedCount == 0) return
        mirrorActive = false
        for (bank in 0 until mirrorBankCount) {
            val handle = mirrorHandles[bank] ?: continue
            handle.invalidateAll()
            handle.consumeDirtyMask()
            populateMirrorBank(bank, handle)
        }
        refreshMirrorMasks()
    }

    companion object {
        const val PROFILE = "lcdc-functional-experimental-v1"
        const val POLICY_WARN = "warn"
        const val POLICY_REFUSE = "refuse"
        const val POLICY_ABORT = "abort"
        val VALID_POLICIES = setOf(POLICY_WARN, POLICY_REFUSE, POLICY_ABORT)
        const val LCDC0_POWER_PORT = "soc-vglib-init.lcdc0-power"
        const val LCDC1_POWER_PORT = "soc-vglib-init.lcdc1-power"
        const val LCDC1_LAYERS_PORT = "soc-vglib-init.lcdc1-layers"
        const val SIZE = 0x1000L
        const val WORDS = 0x400
        const val LOG = 1024
        const val PLL0_CLK9_ILLEGAL_600MHZ = 0x101L
        const val PLL0_CLK9_EVF_400MHZ = 0x102L
        /** Registers zeroed by real-silicon `LCDC1 +0x000 = 0` soft-reset: `+0x028, +0x02C, +0x030..+0x060, +0x160..+0x17C`. */
        val SOFT_RESET_ZERO_OFFSETS: IntArray = buildList {
            add(0x028)
            add(0x02C)
            for (off in 0x030..0x060 step 4) add(off)
            for (off in 0x160..0x17C step 4) add(off)
        }.toIntArray()
        private const val MIRROR_BANK_WORDS = 64
        private const val MIRROR_BANK_BYTES = MIRROR_BANK_WORDS * 4L
        private const val LCDC0_MIRROR_BANKS = 7  // 0x000..0x6FF
        private const val LCDC1_MIRROR_BANKS = 8  // 0x000..0x7FF
        private val LOGGER = Logger.getLogger(LcdcFunctional::class.java.name)
        fun port(instance: Int) = "soc-vglib-init.lcdc$instance-functional"
    }
}
