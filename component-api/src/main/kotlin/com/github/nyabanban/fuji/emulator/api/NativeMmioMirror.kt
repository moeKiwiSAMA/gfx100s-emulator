package com.github.nyabanban.fuji.emulator.api

import java.lang.foreign.MemorySegment
import java.lang.foreign.ValueLayout
import java.lang.invoke.VarHandle
import java.nio.ByteOrder

/**
 * Declarative descriptor for one side-effect-free MMIO register slot inside a [MmioMirrorWindowSpec].
 *
 * The native CPU bridge serves guest MMIO reads matching `(physBase + offset, size == widthBytes)`
 * lock-free directly from the shared off-heap [MemorySegment] whenever the slot's bit in `validMask`
 * is `1`. Any non-matching access width, unmirrored offset (e.g., FIFO pop registers), or cleared
 * valid bit falls straight through to the component's standard Java [MmioDevice.read].
 */
data class MmioMirrorSlotSpec(
    val offset: Long,
    val widthBytes: Int,
) {
    init {
        require(offset in 0L..0xFFFF_FFFFL) { "MMIO mirror slot offset out of u32 range: $offset" }
        require(widthBytes == 1 || widthBytes == 2 || widthBytes == 4) {
            "MMIO mirror slot widthBytes must be 1, 2, or 4 (got $widthBytes)"
        }
        require((offset and (widthBytes - 1).toLong()) == 0L) {
            "MMIO mirror slot offset 0x${offset.toString(16)} must be aligned to $widthBytes bytes"
        }
    }
}

/**
 * Declarative specification of one peripheral MMIO window eligible for lock-free native read/write mirroring.
 *
 * Strictly opt-in and component-declared: the native bridge contains zero hardcoded peripheral logic.
 * - [writableMask]: optional 64-bit mask where bit `i = 1` enables lock-free native passive writes to slot `i`
 *   (exact width only; trigger slots keep bit `0` and always upcall Java).
 * - [writeValueMax]: if `> 0`, passive writes with unsigned 32-bit value `> writeValueMax` fall through to Java
 *   for exact validation (e.g., `511` for `soc-configuration` 9-bit staged words).
 */
data class MmioMirrorWindowSpec(
    val portName: String,
    val windowSize: Long,
    val slots: List<MmioMirrorSlotSpec>,
    val addressOffset: Long = 0L,
    val writableMask: Long = 0L,
    val writeValueMax: Int = 0,
) {
    /** Binary-compatible overload for pre-Phase-7 component JARs compiled against the 4-arg constructor. */
    constructor(
        portName: String,
        windowSize: Long,
        slots: List<MmioMirrorSlotSpec>,
        addressOffset: Long = 0L,
    ) : this(portName, windowSize, slots, addressOffset, 0L, 0)

    init {
        require(portName.isNotBlank()) { "MMIO mirror window portName must not be blank" }
        require(addressOffset >= 0L) { "MMIO mirror addressOffset must be non-negative: $addressOffset" }
        require(windowSize in 1L..0x1_0000_0000L) { "MMIO mirror windowSize out of range: $windowSize" }
        require(slots.size in 1..MAX_SLOTS) { "MMIO mirror slot count must be in 1..$MAX_SLOTS (got ${slots.size})" }
        require(writeValueMax >= 0) { "MMIO mirror writeValueMax must be non-negative: $writeValueMax" }
        val seen = HashSet<Long>(slots.size * 2)
        for (slot in slots) {
            require(slot.offset + slot.widthBytes <= windowSize) {
                "MMIO mirror slot [0x${slot.offset.toString(16)}..+${slot.widthBytes}] exceeds windowSize 0x${windowSize.toString(16)}"
            }
            require(seen.add(slot.offset)) {
                "Duplicate MMIO mirror slot offset 0x${slot.offset.toString(16)} in $portName"
            }
        }
    }

    companion object {
        const val MAX_SLOTS: Int = 64
    }
}

/**
 * Shared off-heap mirror block handle bound to a single [MmioMirrorWindowSpec].
 *
 * Binary ABI layout (little-endian, 8-byte aligned, matching C++ `FujiDynMmioMirrorHeader` +
 * `FujiDynMmioMirrorSlot` + optional 48-byte `FujiDynMmioRwControl`):
 * - Main block:
 *   - `+0x00`: `u64 valid_mask` (bit `i` = 1 enables lock-free read of slot `i`)
 *   - `+0x08`: `u32 slot_count` (`1..64`)
 *   - `+0x0C`: `u32 reserved` (`0`)
 *   - `+0x10 + i * 0x10`: slot `i`: `{ u32 offset, u32 width_bytes, u32 value, u32 reserved }`
 * - Optional [rwControlSegment] (`48` bytes, 8-byte aligned):
 *   - `+0x00`: `u64 writable_mask` (bit `i` = 1 enables lock-free passive write to slot `i`)
 *   - `+0x08`: `u64 dirty_mask` (C++ sets bit `i` on native write; Java atomically consumes)
 *   - `+0x10`: `u64 timed_mask` (bit `i` = 1 checks `live_vtick() < timed_until_vtick` on read)
 *   - `+0x18`: `u64 timed_until_vtick`
 *   - `+0x20`: `u32 timed_expired_value`
 *   - `+0x24`: `u32 timed_upcall_on_expire` (`0` = return expired value, `1` = upcall Java)
 *   - `+0x28`: `u32 write_value_max` (`0` = unrestricted u32, `>0` = fall through if `val > max`)
 *   - `+0x2C`: `u32 reserved`
 *
 * All value & mask updates use release/acquire semantics (`VarHandle.setRelease` / `getAcquire`)
 * pairing with C++ `std::atomic_ref` so concurrent SMP host threads never tear.
 */
class MmioMirrorHandle @JvmOverloads constructor(
    val spec: MmioMirrorWindowSpec,
    val segment: MemorySegment,
    val rwControlSegment: MemorySegment? = null,
) {
    val slotCount: Int = spec.slots.size
    val allSlotsMask: Long = if (slotCount == 64) -1L else (1L shl slotCount) - 1L
    val hasRwControl: Boolean = rwControlSegment != null
    private var validMask: Long = 0L
    private var writableMask: Long = 0L
    var rwFlags: Int = 0
        private set
    private var timedMask: Long = 0L

    init {
        val needed = requiredBytes(slotCount)
        require(segment.byteSize() >= needed) {
            "MMIO mirror MemorySegment too small: ${segment.byteSize()} < $needed"
        }
        require((segment.address() and 7L) == 0L) {
            "MMIO mirror MemorySegment must be 8-byte aligned"
        }
        segment.fill(0.toByte())
        INT_VH.setRelease(segment, OFF_SLOT_COUNT, slotCount)
        for (i in 0 until slotCount) {
            val base = HEADER_BYTES + i.toLong() * SLOT_BYTES
            val slot = spec.slots[i]
            INT_VH.setRelease(segment, base + SLOT_OFF_OFFSET, slot.offset.toInt())
            INT_VH.setRelease(segment, base + SLOT_OFF_WIDTH, slot.widthBytes)
            INT_VH.setRelease(segment, base + SLOT_OFF_VALUE, 0)
        }
        LONG_VH.setRelease(segment, OFF_VALID_MASK, 0L)
        if (rwControlSegment != null) {
            require(rwControlSegment.byteSize() >= RW_CONTROL_BYTES) {
                "MMIO mirror RW control MemorySegment too small: ${rwControlSegment.byteSize()} < $RW_CONTROL_BYTES"
            }
            require((rwControlSegment.address() and 7L) == 0L) {
                "MMIO mirror RW control MemorySegment must be 8-byte aligned"
            }
            rwControlSegment.fill(0.toByte())
            INT_VH.setRelease(rwControlSegment, RW_OFF_WRITE_VALUE_MAX, spec.writeValueMax)
            val initWritable = spec.writableMask and allSlotsMask
            writableMask = initWritable
            LONG_VH.setRelease(rwControlSegment, RW_OFF_WRITABLE_MASK, initWritable)
        }
    }

    /** Publishes [value] to [slotIndex] with release semantics without altering `validMask`. */
    fun writeSlotRaw(slotIndex: Int, value: Int) {
        val off = HEADER_BYTES + slotIndex.toLong() * SLOT_BYTES + SLOT_OFF_VALUE
        INT_VH.setRelease(segment, off, value)
    }

    /** Publishes [value] to [slotIndex] with release semantics and ensures its valid bit is set. */
    fun writeSlot(slotIndex: Int, value: Int) {
        val off = HEADER_BYTES + slotIndex.toLong() * SLOT_BYTES + SLOT_OFF_VALUE
        INT_VH.setRelease(segment, off, value)
        val bit = 1L shl slotIndex
        if ((validMask and bit) == 0L) {
            validMask = validMask or bit
            LONG_VH.setRelease(segment, OFF_VALID_MASK, validMask)
        }
    }

    /** Enables or disables native read mirroring for a single slot. */
    fun setSlotValid(slotIndex: Int, valid: Boolean) {
        val bit = 1L shl slotIndex
        val next = if (valid) (validMask or bit) else (validMask and bit.inv())
        if (next != validMask) {
            validMask = next
            LONG_VH.setRelease(segment, OFF_VALID_MASK, next)
        }
    }

    /** Atomically replaces the entire 64-bit `validMask` with release semantics. */
    fun setValidMask(mask: Long) {
        val masked = mask and allSlotsMask
        if (masked != validMask) {
            validMask = masked
            LONG_VH.setRelease(segment, OFF_VALID_MASK, masked)
        }
    }

    /** Atomically replaces the 64-bit `writableMask` with release semantics (no-op when RW control is absent). */
    fun setWritableMask(mask: Long) {
        val rw = rwControlSegment ?: return
        val masked = mask and allSlotsMask
        if (masked != writableMask) {
            writableMask = masked
            LONG_VH.setRelease(rw, RW_OFF_WRITABLE_MASK, masked)
        }
    }

    /** Atomically replaces the raw 64-bit `writableMask` without masking to `allSlotsMask` (for custom `rwFlags` layouts). */
    fun setWritableMaskRaw(mask: Long) {
        val rw = rwControlSegment ?: return
        if (mask != writableMask) {
            writableMask = mask
            LONG_VH.setRelease(rw, RW_OFF_WRITABLE_MASK, mask)
        }
    }

    /** Atomically updates the opt-in native RW mirror behavior flags (`RW_FLAG_*`). */
    fun setRwFlags(flags: Int) {
        val rw = rwControlSegment ?: return
        if (flags != rwFlags) {
            rwFlags = flags
            INT_VH.setRelease(rw, RW_OFF_RW_FLAGS, flags)
        }
    }

    /** Enables or disables native passive write mirroring for a single slot. */
    fun setSlotWritable(slotIndex: Int, writable: Boolean) {
        val rw = rwControlSegment ?: return
        val bit = 1L shl slotIndex
        val next = if (writable) (writableMask or bit) else (writableMask and bit.inv())
        if (next != writableMask) {
            writableMask = next
            LONG_VH.setRelease(rw, RW_OFF_WRITABLE_MASK, next)
        }
    }

    /** Acquire-reads the current 64-bit `writableMask`. */
    fun currentWritableMask(): Long =
        rwControlSegment?.let { LONG_VH.getAcquire(it, RW_OFF_WRITABLE_MASK) as Long } ?: 0L

    /** Acquire-reads the current 64-bit `dirtyMask` written by native passive writes. */
    fun currentDirtyMask(): Long =
        rwControlSegment?.let { LONG_VH.getAcquire(it, RW_OFF_DIRTY_MASK) as Long } ?: 0L

    /** Atomically reads and clears all 64 bits of `dirtyMask` (zero-cost fastpath when clean). */
    fun consumeDirtyMask(): Long {
        val rw = rwControlSegment ?: return 0L
        if ((LONG_VH.getAcquire(rw, RW_OFF_DIRTY_MASK) as Long) == 0L) return 0L
        return LONG_VH.getAndSet(rw, RW_OFF_DIRTY_MASK, 0L) as Long
    }

    /** Atomically reads and clears only the bits in [subsetMask] from `dirtyMask` (leaving other bits intact). */
    fun consumeDirtyMask(subsetMask: Long): Long {
        val rw = rwControlSegment ?: return 0L
        val cur = LONG_VH.getAcquire(rw, RW_OFF_DIRTY_MASK) as Long
        if ((cur and subsetMask) == 0L) return 0L
        return (LONG_VH.getAndBitwiseAnd(rw, RW_OFF_DIRTY_MASK, subsetMask.inv()) as Long) and subsetMask
    }

    /**
     * Arms vtick-timed busy read handling for slots in [mask]: while `live_vtick() < untilVtick`,
     * C++ returns each slot's stored value lock-free; once `live_vtick() >= untilVtick`, C++ either
     * falls through to Java (`upcallOnExpire = true`) or returns [expiredValue] directly (`false`).
     * Returns `false` if this handle was created without native RW control (caller should fall back to masking `validMask`).
     */
    fun setTimedBusy(
        mask: Long,
        untilVtick: Long,
        expiredValue: Int = 0,
        upcallOnExpire: Boolean = true,
    ): Boolean {
        val rw = rwControlSegment ?: return false
        val masked = mask and allSlotsMask
        LONG_VH.setRelease(rw, RW_OFF_TIMED_UNTIL_VTICK, untilVtick)
        INT_VH.setRelease(rw, RW_OFF_TIMED_EXPIRED_VALUE, expiredValue)
        INT_VH.setRelease(rw, RW_OFF_TIMED_UPCALL_ON_EXPIRE, if (upcallOnExpire) 1 else 0)
        timedMask = masked
        LONG_VH.setRelease(rw, RW_OFF_TIMED_MASK, masked)
        return true
    }

    /** Disables vtick-timed busy read handling for all slots in this window. */
    fun clearTimedBusy() {
        val rw = rwControlSegment ?: return
        if (timedMask != 0L) {
            timedMask = 0L
            LONG_VH.setRelease(rw, RW_OFF_TIMED_MASK, 0L)
        }
    }

    /** Clears all valid, writable, and timed bits so every access falls back to Java until re-populated. */
    fun invalidateAll() {
        if (validMask != 0L) {
            validMask = 0L
            LONG_VH.setRelease(segment, OFF_VALID_MASK, 0L)
        }
        val rw = rwControlSegment
        if (rw != null) {
            if (writableMask != 0L) {
                writableMask = 0L
                LONG_VH.setRelease(rw, RW_OFF_WRITABLE_MASK, 0L)
            }
            if (timedMask != 0L) {
                timedMask = 0L
                LONG_VH.setRelease(rw, RW_OFF_TIMED_MASK, 0L)
            }
        }
    }

    /** Acquire-reads the current mirrored 32-bit value for [slotIndex]. */
    fun readSlot(slotIndex: Int): Int {
        val off = HEADER_BYTES + slotIndex.toLong() * SLOT_BYTES + SLOT_OFF_VALUE
        return INT_VH.getAcquire(segment, off) as Int
    }

    /** Acquire-reads the current 64-bit `validMask`. */
    fun currentValidMask(): Long = LONG_VH.getAcquire(segment, OFF_VALID_MASK) as Long

    companion object {
        const val HEADER_BYTES: Long = 16L
        const val SLOT_BYTES: Long = 16L
        const val OFF_VALID_MASK: Long = 0L
        const val OFF_SLOT_COUNT: Long = 8L
        const val SLOT_OFF_OFFSET: Long = 0L
        const val SLOT_OFF_WIDTH: Long = 4L
        const val SLOT_OFF_VALUE: Long = 8L

        const val RW_CONTROL_BYTES: Long = 48L
        const val RW_OFF_WRITABLE_MASK: Long = 0L
        const val RW_OFF_DIRTY_MASK: Long = 8L
        const val RW_OFF_TIMED_MASK: Long = 16L
        const val RW_OFF_TIMED_UNTIL_VTICK: Long = 24L
        const val RW_OFF_TIMED_EXPIRED_VALUE: Long = 32L
        const val RW_OFF_TIMED_UPCALL_ON_EXPIRE: Long = 36L
        const val RW_OFF_WRITE_VALUE_MAX: Long = 40L
        const val RW_OFF_RW_FLAGS: Long = 44L

        const val RW_FLAG_BLOCK_WRITE_WHILE_TIMED_BUSY: Int = 1
        const val RW_FLAG_IDEMPOTENT_DMA_MUX: Int = 2
        const val RW_FLAG_READ_CLEAR_BIT0_SLOT0: Int = 4
        const val RW_FLAG_DMA_IDLE_CHANNEL_FASTPATH: Int = 8
        const val RW_FLAG_SPI_IDLE_NOOP: Int = 16
        const val RW_FLAG_WRITE_ALLOWED_BITMASK: Int = 32

        private val LONG_VH: VarHandle =
            ValueLayout.JAVA_LONG.withOrder(ByteOrder.LITTLE_ENDIAN).varHandle()
        private val INT_VH: VarHandle =
            ValueLayout.JAVA_INT.withOrder(ByteOrder.LITTLE_ENDIAN).varHandle()

        fun requiredBytes(slotCount: Int): Long {
            require(slotCount in 1..MmioMirrorWindowSpec.MAX_SLOTS) {
                "Invalid MMIO mirror slotCount: $slotCount"
            }
            return HEADER_BYTES + slotCount.toLong() * SLOT_BYTES
        }
    }
}

/**
 * Optional capability implemented by peripheral [HardwareComponent]s whose side-effect-free status,
 * control, or data registers can be read lock-free by the native CPU bridge in `relaxed` mode.
 *
 * `strict` and `discovery` modes NEVER attach mirrors so qualification auditing remains 100% on Java.
 */
interface NativeMmioMirrorPort {
    /** Returns all MMIO windows & safe side-effect-free register slots this component can mirror. */
    fun describeMmioMirrorWindows(): List<MmioMirrorWindowSpec>

    /** Attaches an allocated shared off-heap [MmioMirrorHandle] for [portName] and populates initial values. */
    fun attachMmioMirror(portName: String, handle: MmioMirrorHandle)

    /** Detaches all previously attached mirrors (called on session reset/close before freeing segments). */
    fun detachMmioMirrors()
}
