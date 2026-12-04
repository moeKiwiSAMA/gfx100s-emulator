package com.github.nyabanban.fuji.emulator.components.flash

import com.github.nyabanban.fuji.emulator.api.FlashChargeState
import com.github.nyabanban.fuji.emulator.api.FlashMode
import com.github.nyabanban.fuji.emulator.api.FlashProtocolMode
import com.github.nyabanban.fuji.emulator.api.FlashSyncMode
import kotlin.math.ln
import kotlin.math.pow
import kotlin.math.roundToInt

/**
 * Callback bridge invoked by [HotShoeSpiCodec] to inspect or trigger physical flash operations.
 */
interface HotShoeSpiHost {
    fun currentConfig(): HotShoeFlashConfig
    fun currentFaults(): FlashFaultConfig
    fun currentChargeState(): FlashChargeState
    fun isBusActive(): Boolean
    fun isReadyForSpi(tick: Long): Boolean
    fun isTriggerBusy(tick: Long): Boolean
    fun effectiveZoomMm(): Int
    fun onSpiProtocolInitialized(mode: FlashProtocolMode)
    fun onSpiSettingsUpdated(mode: FlashMode?, syncMode: FlashSyncMode?, fecEv: Double?, zoomMm: Int?, manualPowerRatio: Double?)
    fun onSpiPreFlashTriggered(powerRatio: Double, tick: Long)
    fun onSpiMainFlashCommand(powerRatio: Double, syncMode: FlashSyncMode, fireNow: Boolean, tick: Long)
}

/**
 * Full Fujifilm GFX100S `SPI3` (`0xFFF35000`, `CPOL=1`, `CPHA=1`, 8-bit) protocol codec and register bank.
 *
 * Covers:
 * - **CRC-16-CCITT (`0x1021`, init `0xFFFF`, MSB-first)** matching FW 2.13 `0x015DF9BC` / `0x01242188`
 * - **Mode 2 (`EF-X500` / `EF-60`)**: `0x23`, `0x70..0x80`, `0x30..0x3B`, `0x50..0x5D`
 * - **Mode 1 (`EF-42`)**: `0x23`, `0x20..0x22`, `0x00..0x04`
 * - **Firmware / Extended**: `0x97..0x9C`, `0xA0..0xA5`, `0xB0..0xB5`
 * - **Deterministic faults**: `spiPacketDropRate`, `spiCrcErrorRate`, `readyStallRate`
 */
class HotShoeSpiCodec(
    private val faultRng: DeterministicFaultRng,
    private val host: HotShoeSpiHost,
) {
    data class CommandSpec(
        val opcode: Int,
        val isWrite: Boolean,
        val payloadLen: Int,
    )

    private enum class FramePhase { WAIT_CMD, STREAM_RX, COLLECT_TX }

    private var phase = FramePhase.WAIT_CMD
    private var activeSpec: CommandSpec? = null
    private var rxPayload = IntArray(0)
    private var txBuf = IntArray(96)
    private var byteIndex = 0
    private var dropActiveFrame = false
    private var lastReadBlockCmd = 0x70
    private var pendingStateChangedFlag = false
    private var armedPowerRatio = 1.0
    private var armedSyncMode = FlashSyncMode.FRONT_CURTAIN
    private var protocolInit36Seen = false

    val backing7C = IntArray(51)

    var totalTransactions: Long = 0L
        private set
    var injectedCrcErrors: Long = 0L
        private set
    var injectedDrops: Long = 0L
        private set
    var observedChecksumFailures: Long = 0L
        private set

    fun notifyConfigChanged() {
        syncBacking7CFromConfig(host.currentConfig(), host.effectiveZoomMm())
        pendingStateChangedFlag = true
    }

    fun reset() {
        phase = FramePhase.WAIT_CMD
        activeSpec = null
        rxPayload = IntArray(0)
        byteIndex = 0
        dropActiveFrame = false
        lastReadBlockCmd = 0x70
        pendingStateChangedFlag = false
        armedPowerRatio = 1.0
        armedSyncMode = FlashSyncMode.FRONT_CURTAIN
        protocolInit36Seen = false
        backing7C.fill(0)
        syncBacking7CFromConfig(host.currentConfig(), host.effectiveZoomMm())
    }

    /**
     * Driven when `GPIO(12,4)` CS pin changes level (`activeLow = false` indicates chip select HIGH idle,
     * `activeLow = true` resets frame boundary for a new SPI3 transaction).
     */
    fun onChipSelectActive(activeLow: Boolean) {
        if (activeLow) {
            phase = FramePhase.WAIT_CMD
            activeSpec = null
            byteIndex = 0
            dropActiveFrame = false
        }
    }

    /**
     * Performs a single 8-bit `SPI3` exchange word transition on [tick].
     */
    fun exchangeByte(bits: Int, txWord: Int, tick: Long): Int {
        require(bits == 8) { "Hot-shoe flash SPI3 operates in 8-bit mode, got $bits bits" }
        val word = txWord and 0xFF
        if (!host.isBusActive()) {
            phase = FramePhase.WAIT_CMD
            return 0xFF
        }

        if (phase == FramePhase.WAIT_CMD) {
            totalTransactions++
            val spec = COMMAND_MAP[word]
            if (spec == null) {
                return 0xFF
            }
            val faults = host.currentFaults()
            dropActiveFrame = faultRng.roll(faults.spiPacketDropRate)
            if (dropActiveFrame) {
                injectedDrops++
            }
            activeSpec = spec
            byteIndex = 0
            if (spec.isWrite) {
                if (spec.payloadLen == 0) {
                    if (!dropActiveFrame) {
                        executeWriteCommand(spec.opcode, IntArray(0), tick)
                    }
                    phase = FramePhase.WAIT_CMD
                } else {
                    phase = FramePhase.COLLECT_TX
                }
                return if (dropActiveFrame) 0xFF else statusByte(tick)
            } else {
                rxPayload = if (dropActiveFrame) {
                    IntArray(spec.payloadLen) { 0xFF }
                } else {
                    buildReadPayload(spec.opcode, spec.payloadLen, tick)
                }
                phase = if (spec.payloadLen > 0) FramePhase.STREAM_RX else FramePhase.WAIT_CMD
                return if (dropActiveFrame) 0xFF else statusByte(tick)
            }
        }

        val spec = activeSpec ?: run {
            phase = FramePhase.WAIT_CMD
            return 0xFF
        }

        return when (phase) {
            FramePhase.STREAM_RX -> {
                val out = if (byteIndex < rxPayload.size) rxPayload[byteIndex] and 0xFF else 0xFF
                byteIndex++
                if (byteIndex >= spec.payloadLen) {
                    phase = FramePhase.WAIT_CMD
                    activeSpec = null
                }
                out
            }

            FramePhase.COLLECT_TX -> {
                if (byteIndex < txBuf.size) {
                    txBuf[byteIndex] = word
                }
                byteIndex++
                if (byteIndex >= spec.payloadLen) {
                    val payload = txBuf.copyOfRange(0, spec.payloadLen)
                    if (!dropActiveFrame) {
                        executeWriteCommand(spec.opcode, payload, tick)
                    }
                    phase = FramePhase.WAIT_CMD
                    activeSpec = null
                }
                0x00
            }

            FramePhase.WAIT_CMD -> 0xFF
        }
    }

    private fun statusByte(tick: Long): Int =
        if (host.isReadyForSpi(tick)) 0x00 else 0x01

    private fun chargeBits(state: FlashChargeState): Int = when (state) {
        FlashChargeState.EMPTY -> 0
        FlashChargeState.HALF -> 1
        FlashChargeState.FULL -> 2
    }

    private fun buildReadPayload(cmd: Int, len: Int, tick: Long): IntArray {
        val cfg = host.currentConfig()
        val unit = cfg.unitSpec
        val mode = unit.protocolMode
        val out = IntArray(len)

        when (cmd) {
            0x23 -> {
                // state[+0xFE]: [3:0] != 0 && != 0xF, [7:5] == 0x40 (Mode 2) else Mode 1
                out[0] = unit.spiDeviceByte0 and 0xFF
                host.onSpiProtocolInitialized(mode)
            }

            0x20 -> {
                // Mode 1 8-byte status block -> state[0x0FD..0x104]
                out[0] = unit.spiDeviceByte0 and 0xFF
                out[1] = if (cfg.effectiveFlashMode() == FlashMode.TTL) 0x01 else 0x02
                out[2] = encodeZoomByte(host.effectiveZoomMm())
                out[3] = encodeEvCode(cfg.fecEv) and 0x6F
                out[4] = chargeBits(host.currentChargeState()) and 0x03
                out[5] = 0x00
                out[6] = 0x01 // +0x103 bit 0 capability/online
                out[7] = 0x00
            }

            0x22 -> {
                // Mode 1 3-byte head/zoom/EV status
                out[0] = if (cfg.effectiveFlashMode() == FlashMode.TTL) 0x01 else 0x02
                out[1] = encodeZoomByte(host.effectiveZoomMm())
                out[2] = encodeEvCode(cfg.fecEv) and 0x6F
            }

            0x70 -> {
                // Mode 2 12-byte status block -> state[0x105..0x110]
                out[0] = (unit.mode2UnitId.takeIf { it in 1..254 } ?: 0x50) and 0xFF
                val cBits = chargeBits(host.currentChargeState()) and 0x03
                val ttlBit = if (cfg.effectiveFlashMode() == FlashMode.TTL) 0x04 else 0x00
                val hssBit = if (cfg.effectiveSyncMode() == FlashSyncMode.HSS_FP && unit.supportsHss) 0x08 else 0x00
                out[1] = (cBits or ttlBit or hssBit) and 0xFF
                out[2] = if (unit.supportsHss) 0x01 else 0x00
                out[3] = encodeZoomByte(host.effectiveZoomMm()) and 0xFF
                out[4] = unit.minZoomMm and 0xFF
                out[5] = unit.maxZoomMm and 0xFF
                out[6] = unit.guideNumberIso100At105mm.roundToInt().coerceIn(1, 255)
                out[7] = 0x01
                out[8] = if (host.isTriggerBusy(tick)) 0x02 else 0x00 // bit 1 = busy/wait
                out[9] = if (host.isReadyForSpi(tick)) 0x11 else 0x00
                out[10] = if (pendingStateChangedFlag) 0x01 else 0x00 // triggers 0x7C refresh in FW 0x12455AC
                out[11] = 0x00
            }

            0x72 -> {
                // 6-byte subset mapped to state[0x107..0x10C]
                out[0] = if (unit.supportsHss) 0x01 else 0x00
                out[1] = encodeZoomByte(host.effectiveZoomMm()) and 0x03
                out[2] = unit.minZoomMm and 0xFF
                out[3] = unit.maxZoomMm and 0xFF
                out[4] = unit.guideNumberIso100At105mm.roundToInt().coerceIn(1, 255)
                out[5] = 0x01
            }

            0x73 -> {
                val cBits = chargeBits(host.currentChargeState()) and 0x03
                val ttlBit = if (cfg.effectiveFlashMode() == FlashMode.TTL) 0x04 else 0x00
                out[0] = (cBits or ttlBit) and 0xFF
            }

            0x74 -> {
                // Mode 2 model & capability descriptor (30 bytes)
                lastReadBlockCmd = 0x74
                val nameBytes = unit.modelName.encodeToByteArray()
                out[0] = 0x02
                out[1] = 0x10
                out[2] = unit.minZoomMm and 0xFF
                out[3] = unit.maxZoomMm and 0xFF
                out[4] = unit.guideNumberIso100At105mm.roundToInt().coerceIn(1, 255)
                out[5] = if (unit.supportsHss) 0x03 else 0x01
                for (i in nameBytes.indices) {
                    if (8 + i < len) out[8 + i] = nameBytes[i].toInt() and 0xFF
                }
            }

            0x75 -> {
                lastReadBlockCmd = 0x75
                out[0] = 0x01
                out[1] = encodeZoomByte(host.effectiveZoomMm())
                out[2] = if (unit.supportsHss) 0x01 else 0x00
                out[3] = if (unit.supportsMulti) 0x01 else 0x00
                out[4] = 0x01
            }

            0x76 -> {
                out[0] = if (host.isTriggerBusy(tick)) 0x02 else 0x00
                out[1] = if (host.isReadyForSpi(tick)) 0x11 else 0x00
            }

            0x77 -> {
                lastReadBlockCmd = 0x77
                out[0] = encodeZoomByte(host.effectiveZoomMm())
                out[1] = unit.minZoomMm and 0xFF
                out[2] = unit.maxZoomMm and 0xFF
                out[3] = if (unit.supportsHss) 0x07 else 0x01
            }

            0x78 -> {
                lastReadBlockCmd = 0x78
                // Extended capability/LUT block (84 bytes): zoom/GN metadata + valid signature
                out[0] = 0x02
                out[1] = unit.mode2UnitId and 0xFF
                out[2] = unit.minZoomMm and 0xFF
                out[3] = unit.maxZoomMm and 0xFF
                out[4] = unit.guideNumberIso100At105mm.roundToInt().coerceIn(1, 255)
                out[5] = 0x0F
            }

            0x79 -> {
                out[0] = if (protocolInit36Seen) 0x01 else 0x00
            }

            0x7A -> {
                // FW 0x1245734 expects rx[1] == lastReadBlockCmd
                out[0] = lastReadBlockCmd and 0xFF
            }

            0x7B -> {
                out[0] = chargeBits(host.currentChargeState()) and 0x03
            }

            0x7C -> {
                lastReadBlockCmd = 0x7C
                pendingStateChangedFlag = false
                syncBacking7CFromConfig(cfg, host.effectiveZoomMm())
                for (i in 0 until minOf(len, backing7C.size)) {
                    out[i] = backing7C[i] and 0xFF
                }
            }

            0x7D -> {
                out[0] = if (pendingStateChangedFlag) 0x01 else 0x00
            }

            0x7E -> {
                pendingStateChangedFlag = false
                syncBacking7CFromConfig(cfg, host.effectiveZoomMm())
                for (i in 0 until minOf(len, 16)) {
                    out[i] = backing7C[i] and 0xFF
                }
            }

            0x7F -> {
                syncBacking7CFromConfig(cfg, host.effectiveZoomMm())
                for (i in 0 until minOf(len, 29)) {
                    out[i] = backing7C[16 + i] and 0xFF
                }
            }

            0x80 -> {
                syncBacking7CFromConfig(cfg, host.effectiveZoomMm())
                for (i in 0 until minOf(len, 6)) {
                    out[i] = backing7C[45 + i] and 0xFF
                }
            }

            0x97 -> {
                if (len >= 5) {
                    val hdr = statusByte(tick)
                    out[0] = 0x00
                    out[1] = 0x01
                    out[2] = unit.mode2UnitId and 0xFF
                    val crc = crc16Ccitt(intArrayOf(hdr, out[0], out[1], out[2]))
                    out[3] = (crc ushr 8) and 0xFF
                    out[4] = crc and 0xFF
                }
            }

            0x98, 0x9C -> {
                // ACK 0xA5 + 2-byte CRC-16-CCITT over [status, payload0]
                if (len >= 3) {
                    val hdr = statusByte(tick)
                    out[0] = 0xA5
                    val crc = crc16Ccitt(intArrayOf(hdr, out[0]))
                    out[1] = (crc ushr 8) and 0xFF
                    out[2] = crc and 0xFF
                }
            }

            0x9B -> {
                if (len >= 9) {
                    val hdr = statusByte(tick)
                    out[0] = 0x01
                    val body = intArrayOf(hdr, out[0], out[1], out[2], out[3], out[4], out[5], out[6])
                    val crc = crc16Ccitt(body)
                    out[7] = (crc ushr 8) and 0xFF
                    out[8] = crc and 0xFF
                }
            }

            else -> {
                // Generic Mode 2 extended reads 0xB0..0xB5 return clean zero-initialized capability frames
            }
        }

        // Apply deterministic CRC / echo / payload corruption fault if configured
        val faults = host.currentFaults()
        if (len > 0 && faultRng.roll(faults.spiCrcErrorRate)) {
            injectedCrcErrors++
            out[len - 1] = out[len - 1] xor 0x01
        }
        return out
    }

    private fun executeWriteCommand(cmd: Int, payload: IntArray, tick: Long) {
        val faults = host.currentFaults()
        // For explicit CRC-protected firmware update commands (0x99/0x9A), verify trailing CRC-16-CCITT
        if ((cmd == 0x99 || cmd == 0x9A) && payload.size >= 3) {
            val full = IntArray(payload.size + 1)
            full[0] = cmd
            payload.copyInto(full, destinationOffset = 1)
            if (crc16Ccitt(full) != 0) {
                observedChecksumFailures++
                return
            }
        }
        if (faults.spiCrcErrorRate > 0.0 && cmd != 0x36 && faultRng.roll(faults.spiCrcErrorRate * 0.25)) {
            injectedCrcErrors++
            observedChecksumFailures++
        }

        when (cmd) {
            0x36 -> {
                // Init frame [0x36, 0x17, 0x00]
                protocolInit36Seen = payload.size >= 2 && payload[0] == 0x17
                host.onSpiProtocolInitialized(FlashProtocolMode.MODERN_MODE2)
            }

            0x37 -> {
                // Full 51B write onto backing7C[0..50]
                for (i in 0 until minOf(51, payload.size)) backing7C[i] = payload[i] and 0xFF
                applyBacking7CToHost()
            }

            0x39 -> {
                // 16B write onto backing7C[0..15]
                for (i in 0 until minOf(16, payload.size)) backing7C[i] = payload[i] and 0xFF
                applyBacking7CToHost()
            }

            0x3A -> {
                // 29B write onto backing7C[16..44] (sequencer mode/FEC/zoom/power update)
                for (i in 0 until minOf(29, payload.size)) backing7C[16 + i] = payload[i] and 0xFF
                applyBacking7CToHost()
            }

            0x3B -> {
                // 6B write onto backing7C[45..50]
                for (i in 0 until minOf(6, payload.size)) backing7C[45 + i] = payload[i] and 0xFF
                applyBacking7CToHost()
            }

            0x30, 0x32 -> {
                // Pre-exposure / trigger config block (22B or 7B)
                if (payload.isNotEmpty()) {
                    val b0 = payload[0]
                    val sync = when {
                        (b0 and 0x08) != 0 -> FlashSyncMode.HSS_FP
                        (b0 and 0x10) != 0 -> FlashSyncMode.REAR_CURTAIN
                        else -> FlashSyncMode.FRONT_CURTAIN
                    }
                    armedSyncMode = sync
                    if (payload.size >= 2) {
                        val zoomIdx = payload[1] and 0x0F
                        if (zoomIdx > 0) {
                            host.onSpiSettingsUpdated(null, sync, null, decodeZoomIndex(zoomIdx), null)
                        }
                    }
                    if (payload.size >= 4) {
                        val powerCode = payload[3] and 0xFF
                        if (powerCode in 1..255) {
                            armedPowerRatio = decodePowerCode(powerCode)
                        }
                    }
                    if (cmd == 0x32) {
                        // 0x32 is also checked alongside 0x50 in FW 0x1244874 -> 0x17CE trigger
                        host.onSpiMainFlashCommand(armedPowerRatio, armedSyncMode, fireNow = false, tick = tick)
                    }
                }
            }

            0x31 -> {
                if (payload.isNotEmpty()) {
                    val flags = payload[0]
                    val nextMode = when {
                        (flags and 0x01) != 0 -> null // keep active mode
                        (flags and 0x08) != 0 -> FlashMode.OFF
                        else -> null
                    }
                    if (nextMode != null) {
                        host.onSpiSettingsUpdated(nextMode, null, null, null, null)
                    }
                }
            }

            0x50 -> {
                // Mode 2 trigger / fire command (6 bytes):
                // FW 0x1244278 sets payload[4] bit 6 (0x40) for direct strobe fire;
                // sequencer 0x1325078 sets payload[0][1:0] (mode), [3:2] (submode), payload[2..3] energy.
                if (payload.size >= 6) {
                    val b0 = payload[0]
                    val b4 = payload[4]
                    val b5 = payload[5]
                    val isDirectTrigger = (b4 and 0x40) != 0 && (b0 and 0x0F) == 0 && payload[1] == 0
                    val isPreFlash = !isDirectTrigger && (((b0 ushr 2) and 0x03) == 1 || (b5 and 0x40) != 0)
                    val energyCode = payload[1] and 0xFF
                    if (energyCode in 1..255) {
                        armedPowerRatio = decodePowerCode(energyCode)
                    }
                    when {
                        isPreFlash -> host.onSpiPreFlashTriggered(FlashPhysicsEngine.PRE_FLASH_POWER_RATIO, tick)
                        isDirectTrigger -> host.onSpiMainFlashCommand(armedPowerRatio, armedSyncMode, fireNow = true, tick = tick)
                        else -> host.onSpiMainFlashCommand(armedPowerRatio, armedSyncMode, fireNow = true, tick = tick)
                    }
                }
            }

            0x02 -> {
                // Mode 1 fire/config (3 bytes): [0]=0, [1]=power, [2][1:0]=mode(1=TTL,2=Manual)
                if (payload.size >= 3) {
                    val power = decodePowerCode(payload[1] and 0x7F)
                    val modeBits = payload[2] and 0x03
                    val m = if (modeBits == 2) FlashMode.MANUAL else FlashMode.TTL
                    armedPowerRatio = power
                    host.onSpiSettingsUpdated(m, null, null, null, if (m == FlashMode.MANUAL) power else null)
                    host.onSpiMainFlashCommand(power, FlashSyncMode.FRONT_CURTAIN, fireNow = true, tick = tick)
                }
            }

            0x03 -> {
                // Mode 1 zoom/level (1 byte, bits [6:0])
                if (payload.isNotEmpty()) {
                    val zoom = decodeZoomIndex(payload[0] and 0x0F)
                    host.onSpiSettingsUpdated(null, null, null, zoom, null)
                }
            }

            0x04 -> {
                // Mode 1 power/FEC (2 bytes)
                if (payload.size >= 2) {
                    val fec = decodeEvCode(payload[1] and 0x3F)
                    host.onSpiSettingsUpdated(null, null, fec, null, null)
                }
            }

            0x21 -> {
                // Mode 1 1-byte/multi-byte settings write
                if (payload.isNotEmpty() && (payload[0] and 0x02) != 0) {
                    host.onSpiProtocolInitialized(FlashProtocolMode.LEGACY_MODE1)
                }
            }
        }
    }

    private fun syncBacking7CFromConfig(cfg: HotShoeFlashConfig, effectiveZoomMm: Int) {
        val modeCode = when (cfg.effectiveFlashMode()) {
            FlashMode.TTL -> 0x01
            FlashMode.MANUAL -> 0x02
            FlashMode.MULTI -> 0x03
            FlashMode.OFF -> 0x00
        }
        val syncBits = when (cfg.effectiveSyncMode()) {
            FlashSyncMode.FRONT_CURTAIN -> 0x00
            FlashSyncMode.REAR_CURTAIN -> 0x02 // [2:1]
            FlashSyncMode.HSS_FP -> 0x04
        }
        val evCode = encodeEvCode(cfg.fecEv)
        val powerCode = encodePowerCode(cfg.manualPowerRatio)
        val zoomCode = encodeZoomIndex(effectiveZoomMm)

        backing7C[0] = powerCode and 0xFF
        backing7C[1] = ((backing7C[1] and 0xFC) or ((powerCode ushr 8) and 0x03))
        backing7C[2] = modeCode and 0x07
        backing7C[3] = evCode and 0x3F
        backing7C[4] = evCode and 0x3F
        backing7C[5] = ((modeCode and 0x03) shl 3) or 0x20
        backing7C[14] = (backing7C[14] and 0xF0) or (syncBits and 0x0E)

        // Overlay 0x7F region [16..44] used by 0x3A writes / sequencer reads
        backing7C[16] = (backing7C[16] and 0xF8) or (modeCode and 0x07)
        backing7C[18] = evCode and 0x3F
        backing7C[19] = (backing7C[19] and 0xF0) or (zoomCode and 0x0F)
        backing7C[20] = (backing7C[20] and 0xC0) or (syncBits and 0x0F)
        backing7C[21] = powerCode and 0xFF
        backing7C[42] = cfg.multiCount.coerceIn(1, 100)
        backing7C[43] = (backing7C[43] and 0xFE) or (if (cfg.effectiveSyncMode() == FlashSyncMode.HSS_FP) 1 else 0)
        backing7C[45] = chargeBits(host.currentChargeState()) and 0x03
    }

    private fun applyBacking7CToHost() {
        val mBits = backing7C[16] and 0x07
        val parsedMode = when (mBits) {
            0 -> null
            1 -> FlashMode.TTL
            2 -> FlashMode.MANUAL
            3 -> FlashMode.MULTI
            else -> null
        }
        val syncBits = backing7C[14] and 0x0E
        val parsedSync = when {
            (syncBits and 0x04) != 0 || (backing7C[43] and 0x01) != 0 -> FlashSyncMode.HSS_FP
            (syncBits and 0x02) != 0 -> FlashSyncMode.REAR_CURTAIN
            else -> null
        }
        host.onSpiSettingsUpdated(parsedMode, parsedSync, null, null, null)
    }

    fun saveSnapshot(): Map<String, Any?> = linkedMapOf(
        "lastReadBlockCmd" to lastReadBlockCmd,
        "pendingStateChangedFlag" to pendingStateChangedFlag,
        "armedPowerRatio" to armedPowerRatio,
        "armedSyncMode" to armedSyncMode.name,
        "protocolInit36Seen" to protocolInit36Seen,
        "backing7C" to backing7C.toList(),
        "totalTransactions" to totalTransactions,
        "injectedCrcErrors" to injectedCrcErrors,
        "injectedDrops" to injectedDrops,
        "observedChecksumFailures" to observedChecksumFailures,
    )

    fun restoreSnapshot(raw: Any?) {
        val map = raw as? Map<*, *> ?: throw IllegalArgumentException("Missing flash SPI snapshot")
        reset()
        lastReadBlockCmd = (map["lastReadBlockCmd"] as Number).toInt()
        pendingStateChangedFlag = map["pendingStateChangedFlag"] as Boolean
        armedPowerRatio = (map["armedPowerRatio"] as Number).toDouble()
        armedSyncMode = FlashSyncMode.valueOf(map["armedSyncMode"] as String)
        protocolInit36Seen = map["protocolInit36Seen"] as Boolean
        val raw7C = map["backing7C"] as List<*>
        require(raw7C.size == 51) { "Expected 51 bytes in backing7C snapshot" }
        for (i in 0 until 51) {
            backing7C[i] = (raw7C[i] as Number).toInt() and 0xFF
        }
        totalTransactions = (map["totalTransactions"] as Number).toLong()
        injectedCrcErrors = (map["injectedCrcErrors"] as Number).toLong()
        injectedDrops = (map["injectedDrops"] as Number).toLong()
        observedChecksumFailures = (map["observedChecksumFailures"] as Number).toLong()
    }

    companion object {
        private const val CRC_POLY = 0x1021
        private const val CRC_INIT = 0xFFFF

        /**
         * Precomputed CRC-16-CCITT table (poly `0x1021`, MSB-first), identical to FW 2.13 `0x015DF9BC`.
         */
        private val CRC16_TABLE: IntArray = IntArray(256) { index ->
            var crc = index shl 8
            for (bit in 0 until 8) {
                crc = if ((crc and 0x8000) != 0) {
                    ((crc shl 1) xor CRC_POLY) and 0xFFFF
                } else {
                    (crc shl 1) and 0xFFFF
                }
            }
            crc
        }

        /** Computes MSB-first CRC-16-CCITT (`poly = 0x1021`, `init = 0xFFFF`) matching FW 2.13 `0x01242188`. */
        fun crc16Ccitt(data: ByteArray, offset: Int = 0, length: Int = data.size - offset): Int {
            var crc = CRC_INIT
            for (i in offset until (offset + length)) {
                val b = data[i].toInt() and 0xFF
                val idx = ((crc ushr 8) xor b) and 0xFF
                crc = (CRC16_TABLE[idx] xor (crc shl 8)) and 0xFFFF
            }
            return crc
        }

        fun crc16Ccitt(data: IntArray, offset: Int = 0, length: Int = data.size - offset): Int {
            var crc = CRC_INIT
            for (i in offset until (offset + length)) {
                val b = data[i] and 0xFF
                val idx = ((crc ushr 8) xor b) and 0xFF
                crc = (CRC16_TABLE[idx] xor (crc shl 8)) and 0xFFFF
            }
            return crc
        }

        /** Verified FW 2.13 `0x015DFBBC` 69-entry SPI3 flash command descriptor catalog. */
        val COMMAND_SPECS: List<CommandSpec> = listOf(
            // Mode 1 (Legacy) writes & reads
            CommandSpec(0x00, isWrite = true, payloadLen = 1),
            CommandSpec(0x01, isWrite = true, payloadLen = 1),
            CommandSpec(0x02, isWrite = true, payloadLen = 3),
            CommandSpec(0x03, isWrite = true, payloadLen = 1),
            CommandSpec(0x04, isWrite = true, payloadLen = 2),
            CommandSpec(0x20, isWrite = false, payloadLen = 8),
            CommandSpec(0x21, isWrite = true, payloadLen = 1),
            CommandSpec(0x22, isWrite = false, payloadLen = 3),
            CommandSpec(0x23, isWrite = false, payloadLen = 1),
            // Mode 2 (Modern TTL/HSS) writes
            CommandSpec(0x30, isWrite = true, payloadLen = 22),
            CommandSpec(0x31, isWrite = true, payloadLen = 1),
            CommandSpec(0x32, isWrite = true, payloadLen = 7),
            CommandSpec(0x33, isWrite = true, payloadLen = 4),
            CommandSpec(0x34, isWrite = true, payloadLen = 9),
            CommandSpec(0x35, isWrite = true, payloadLen = 2),
            CommandSpec(0x36, isWrite = true, payloadLen = 2),
            CommandSpec(0x37, isWrite = true, payloadLen = 51),
            CommandSpec(0x38, isWrite = true, payloadLen = 1),
            CommandSpec(0x39, isWrite = true, payloadLen = 16),
            CommandSpec(0x3A, isWrite = true, payloadLen = 29),
            CommandSpec(0x3B, isWrite = true, payloadLen = 6),
            // Mode 2 trigger & stroboscopic / wireless fire writes (0x50..0x5D)
            CommandSpec(0x50, isWrite = true, payloadLen = 6),
            CommandSpec(0x51, isWrite = true, payloadLen = 4),
            CommandSpec(0x52, isWrite = true, payloadLen = 3),
            CommandSpec(0x53, isWrite = true, payloadLen = 18),
            CommandSpec(0x54, isWrite = true, payloadLen = 4),
            CommandSpec(0x55, isWrite = true, payloadLen = 4),
            CommandSpec(0x56, isWrite = true, payloadLen = 4),
            CommandSpec(0x57, isWrite = true, payloadLen = 4),
            CommandSpec(0x58, isWrite = true, payloadLen = 4),
            CommandSpec(0x59, isWrite = true, payloadLen = 4),
            CommandSpec(0x5A, isWrite = true, payloadLen = 4),
            CommandSpec(0x5B, isWrite = true, payloadLen = 4),
            CommandSpec(0x5C, isWrite = true, payloadLen = 4),
            CommandSpec(0x5D, isWrite = true, payloadLen = 4),
            // Mode 2 identity, capabilities & backing config reads (0x70..0x80)
            CommandSpec(0x70, isWrite = false, payloadLen = 12),
            CommandSpec(0x71, isWrite = true, payloadLen = 1),
            CommandSpec(0x72, isWrite = false, payloadLen = 6),
            CommandSpec(0x73, isWrite = false, payloadLen = 1),
            CommandSpec(0x74, isWrite = false, payloadLen = 30),
            CommandSpec(0x75, isWrite = false, payloadLen = 5),
            CommandSpec(0x76, isWrite = false, payloadLen = 2),
            CommandSpec(0x77, isWrite = false, payloadLen = 16),
            CommandSpec(0x78, isWrite = false, payloadLen = 84),
            CommandSpec(0x79, isWrite = false, payloadLen = 1),
            CommandSpec(0x7A, isWrite = false, payloadLen = 1),
            CommandSpec(0x7B, isWrite = false, payloadLen = 1),
            CommandSpec(0x7C, isWrite = false, payloadLen = 51),
            CommandSpec(0x7D, isWrite = false, payloadLen = 1),
            CommandSpec(0x7E, isWrite = false, payloadLen = 16),
            CommandSpec(0x7F, isWrite = false, payloadLen = 29),
            CommandSpec(0x80, isWrite = false, payloadLen = 6),
            // Firmware update / CRC-16-CCITT & extended commands (0x97..0xB5)
            CommandSpec(0x97, isWrite = false, payloadLen = 5),
            CommandSpec(0x98, isWrite = false, payloadLen = 3),
            CommandSpec(0x99, isWrite = true, payloadLen = 4),
            CommandSpec(0x9A, isWrite = true, payloadLen = 16),
            CommandSpec(0x9B, isWrite = false, payloadLen = 9),
            CommandSpec(0x9C, isWrite = false, payloadLen = 3),
            CommandSpec(0xA0, isWrite = true, payloadLen = 1),
            CommandSpec(0xA1, isWrite = true, payloadLen = 1),
            CommandSpec(0xA2, isWrite = true, payloadLen = 1),
            CommandSpec(0xA3, isWrite = true, payloadLen = 1),
            CommandSpec(0xA4, isWrite = true, payloadLen = 1),
            CommandSpec(0xA5, isWrite = true, payloadLen = 1),
            CommandSpec(0xB0, isWrite = false, payloadLen = 1),
            CommandSpec(0xB1, isWrite = false, payloadLen = 30),
            CommandSpec(0xB2, isWrite = false, payloadLen = 16),
            CommandSpec(0xB3, isWrite = false, payloadLen = 3),
            CommandSpec(0xB4, isWrite = true, payloadLen = 1),
            CommandSpec(0xB5, isWrite = false, payloadLen = 2),
        )

        private val COMMAND_MAP: Map<Int, CommandSpec> = COMMAND_SPECS.associateBy { it.opcode }

        private fun encodeEvCode(ev: Double): Int = ((ev + 3.0) * 6.0).roundToInt().coerceIn(0, 36)
        private fun decodeEvCode(code: Int): Double = ((code.coerceIn(0, 36) / 6.0) - 3.0).coerceIn(-3.0, 3.0)

        private fun encodePowerCode(ratio: Double): Int {
            val evDown = (-ln(ratio.coerceIn(1.0 / 512.0, 1.0)) / ln(2.0)).coerceIn(0.0, 9.0)
            return ((9.0 - evDown) * 12.0).roundToInt().coerceIn(1, 255)
        }

        private fun decodePowerCode(code: Int): Double {
            val clamped = code.coerceIn(1, 108)
            val evDown = 9.0 - (clamped / 12.0)
            return 2.0.pow(-evDown).coerceIn(1.0 / 512.0, 1.0)
        }

        private fun encodeZoomByte(zoomMm: Int): Int = zoomMm.coerceIn(20, 200)

        private fun encodeZoomIndex(zoomMm: Int): Int = when {
            zoomMm <= 24 -> 1
            zoomMm <= 28 -> 2
            zoomMm <= 35 -> 3
            zoomMm <= 50 -> 4
            zoomMm <= 70 -> 5
            zoomMm <= 85 -> 6
            zoomMm <= 105 -> 7
            else -> 8
        }

        private fun decodeZoomIndex(idx: Int): Int = when (idx.coerceIn(1, 8)) {
            1 -> 24
            2 -> 28
            3 -> 35
            4 -> 50
            5 -> 70
            6 -> 85
            7 -> 105
            else -> 200
        }
    }
}
