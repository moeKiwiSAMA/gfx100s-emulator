package com.github.nyabanban.fuji.emulator.components.sdcard

import java.nio.ByteBuffer
import java.util.TreeMap
import java.util.concurrent.locks.ReentrantLock
import java.util.logging.Level
import java.util.logging.Logger
import kotlin.concurrent.withLock

/**
 * Coherent async write-back + multi-slot pooled LRU read-ahead block cache wrapping any [SdBlockStore].
 *
 * - Writes pack 512-byte sectors into pooled **64 KiB (128-sector) extent slabs** tracked by a
 *   128-bit dirty bitmask inside a bounded dirty extent [TreeMap] (default 32 MiB), eliminating
 *   per-sector `ByteArray(512)` allocations and boxing during 102MP RAW / 4K400M movie bursts.
 * - A dedicated daemon thread (`fuji-sd-io-writer-slotN`) drains dirty extents in contiguous runs
 *   (up to 1 MiB per coalesced `delegate.write`) into a reusable flush buffer and executes deferred
 *   [flushIfConsistent] materialization outside the cache lock.
 * - Strict read-after-write coherence: reads always consult `dirtyExtents` -> single contiguous
 *   in-flight run -> 12-slot pooled LRU read-ahead cache -> `delegate` (guarded by a monotonic
 *   [cacheEpoch] to prevent stale read-ahead installation under concurrent flushes).
 * - Strict durability: [flush], [setReadOnly], [computeLogicalSha256], and [close] drain every
 *   dirty and in-flight sector synchronously and invoke `delegate.flush()` before returning.
 */
internal class AsyncBufferedBlockStore(
    private val delegate: SdBlockStore,
    private val slot: Int,
    private val maxDirtyBytes: Int = DEFAULT_MAX_DIRTY_BYTES,
    private val readAheadBytes: Int = DEFAULT_READ_AHEAD_BYTES,
    private val maxCoalesceBytes: Int = DEFAULT_MAX_COALESCE_BYTES,
) : SdBlockStore {
    companion object {
        const val DEFAULT_MAX_DIRTY_BYTES = 32 * 1024 * 1024 // 32 MiB bounded dirty cache
        const val DEFAULT_READ_AHEAD_BYTES = 256 * 1024      // 256 KiB sequential read-ahead
        const val DEFAULT_MAX_COALESCE_BYTES = 1024 * 1024   // 1 MiB max contiguous flush batch
        private const val EXTENT_SHIFT = 7                   // 128 sectors = 64 KiB per extent slab
        private const val EXTENT_SECTORS = 1 shl EXTENT_SHIFT
        private const val EXTENT_MASK = EXTENT_SECTORS - 1
        private const val EXTENT_BYTES = EXTENT_SECTORS * SECTOR_BYTES
        private const val READ_CACHE_SLOTS = 12              // 12-slot pooled LRU read cache
        private const val COALESCE_WAIT_NANOS = 2_000_000L   // 2 ms write-combining window for small bursts
        private const val RANDOM_READ_PREFETCH_BYTES = 16 * 1024
        private val logger: Logger = Logger.getLogger(AsyncBufferedBlockStore::class.java.name)
    }

    init {
        require(maxDirtyBytes >= SECTOR_BYTES && maxDirtyBytes % SECTOR_BYTES == 0) {
            "maxDirtyBytes must be positive and 512-byte sector aligned"
        }
        require(readAheadBytes >= SECTOR_BYTES && readAheadBytes % SECTOR_BYTES == 0) {
            "readAheadBytes must be positive and 512-byte sector aligned"
        }
        require(maxCoalesceBytes >= SECTOR_BYTES && maxCoalesceBytes % SECTOR_BYTES == 0) {
            "maxCoalesceBytes must be positive and 512-byte sector aligned"
        }
    }

    private class DirtySlab(val data: ByteArray) {
        var maskLo: Long = 0L // sectors 0..63
        var maskHi: Long = 0L // sectors 64..127
        var dirtyCount: Int = 0

        fun isDirty(idx: Int): Boolean =
            if (idx < 64) ((maskLo ushr idx) and 1L) != 0L else ((maskHi ushr (idx - 64)) and 1L) != 0L

        fun markRangeDirty(startIdx: Int, count: Int): Int {
            var added = 0
            val end = startIdx + count
            if (startIdx < 64) {
                val loEnd = minOf(end, 64)
                val loLen = loEnd - startIdx
                val bits = if (loLen == 64) -1L else ((1L shl loLen) - 1L) shl startIdx
                val newlySet = bits and maskLo.inv()
                if (newlySet != 0L) {
                    maskLo = maskLo or bits
                    added += java.lang.Long.bitCount(newlySet)
                }
            }
            if (end > 64) {
                val hiStart = maxOf(startIdx, 64) - 64
                val hiLen = (end - 64) - hiStart
                val bits = if (hiLen == 64) -1L else ((1L shl hiLen) - 1L) shl hiStart
                val newlySet = bits and maskHi.inv()
                if (newlySet != 0L) {
                    maskHi = maskHi or bits
                    added += java.lang.Long.bitCount(newlySet)
                }
            }
            dirtyCount += added
            return added
        }

        fun clearRange(startIdx: Int, count: Int): Int {
            var removed = 0
            val end = startIdx + count
            if (startIdx < 64) {
                val loEnd = minOf(end, 64)
                val loLen = loEnd - startIdx
                val bits = if (loLen == 64) -1L else ((1L shl loLen) - 1L) shl startIdx
                val cleared = maskLo and bits
                if (cleared != 0L) {
                    maskLo = maskLo and bits.inv()
                    removed += java.lang.Long.bitCount(cleared)
                }
            }
            if (end > 64) {
                val hiStart = maxOf(startIdx, 64) - 64
                val hiLen = (end - 64) - hiStart
                val bits = if (hiLen == 64) -1L else ((1L shl hiLen) - 1L) shl hiStart
                val cleared = maskHi and bits
                if (cleared != 0L) {
                    maskHi = maskHi and bits.inv()
                    removed += java.lang.Long.bitCount(cleared)
                }
            }
            dirtyCount -= removed
            return removed
        }

        fun firstDirtyIdx(): Int =
            if (maskLo != 0L) java.lang.Long.numberOfTrailingZeros(maskLo)
            else if (maskHi != 0L) 64 + java.lang.Long.numberOfTrailingZeros(maskHi)
            else -1

        fun contiguousDirtyRun(startIdx: Int, maxLen: Int): Int {
            if (maxLen <= 0 || startIdx >= EXTENT_SECTORS) return 0
            var run = 0
            var idx = startIdx
            if (idx < 64) {
                val shifted = maskLo ushr idx
                val avail = minOf(64 - idx, maxLen)
                val ones = java.lang.Long.numberOfTrailingZeros(shifted.inv())
                val take = minOf(ones, avail)
                run += take
                idx += take
                if (take < avail || run >= maxLen) return run
            }
            if (idx >= 64 && run < maxLen) {
                val hiIdx = idx - 64
                val shifted = maskHi ushr hiIdx
                val avail = minOf(64 - hiIdx, maxLen - run)
                val ones = java.lang.Long.numberOfTrailingZeros(shifted.inv())
                run += minOf(ones, avail)
            }
            return run
        }

        fun isEmpty(): Boolean = dirtyCount == 0
    }

    private class ReadCacheSlot(
        var startLba: Long = -1L,
        var sectorCount: Int = 0,
        var data: ByteArray = EMPTY_BYTES,
        var lastUsedSeq: Long = 0L,
    )

    private val maxDirtySectors: Int = maxDirtyBytes / SECTOR_BYTES
    private val maxCoalesceSectors: Int = maxCoalesceBytes / SECTOR_BYTES
    private val minCoalesceSectors: Int = minOf(maxCoalesceSectors, maxOf(1, minOf(2048, maxDirtySectors / 4)))
    private val maxSlabPoolCount: Int = maxOf(8, (maxDirtyBytes / EXTENT_BYTES) + 4)

    // Strict lock ordering: NEVER acquire delegateIoLock while holding cacheLock.
    private val delegateIoLock = ReentrantLock()
    private val cacheLock = ReentrantLock()
    private val workAvailable = cacheLock.newCondition()
    private val spaceAvailable = cacheLock.newCondition()
    private val drained = cacheLock.newCondition()

    // 64 KiB dirty extent slabs keyed by (lba ushr 7) + 1-entry MRU slab cache (zero TreeMap/boxing on sequential bursts)
    private val dirtyExtents = TreeMap<Long, DirtySlab>()
    private var dirtySectorCount = 0
    private var lastDirtyExtentId = -1L
    private var lastDirtySlab: DirtySlab? = null
    private val slabPool = ArrayDeque<ByteArray>()

    // Single contiguous in-flight flush run (only writerThread ever writes to delegate)
    private var inFlightStartLba = -1L
    private var inFlightSectorCount = 0
    private var inFlightBytes: ByteArray = EMPTY_BYTES
    private var reusableBatchBuffer: ByteArray = EMPTY_BYTES

    private var pendingConsistentFlush = false
    private var flushRequested = false
    private var writerBusy = false
    private var writerWaiting = false
    private var stopping = false
    private var closed = false
    private var asyncFailure: Throwable? = null
    private var cacheEpoch = 0L

    // Multi-slot pooled LRU read-ahead cache (12 slots x up to 256 KiB)
    private val readCacheSlots = Array(READ_CACHE_SLOTS) { ReadCacheSlot() }
    private var activeReadCacheSlots = 0
    private val readBufPool = ArrayDeque<ByteArray>()
    private var readCacheSeq = 0L
    private var lastReadMissEndLba = -1L

    // Diagnostics / telemetry counters (guarded by cacheLock)
    private var readHits = 0L
    private var readMisses = 0L
    private var coalescedWrites = 0L
    private var coalescedSectors = 0L
    private var bytesFlushed = 0L
    private var backpressureWaits = 0L
    private var syncFlushCount = 0L

    private val writerThread = Thread(::writerLoop, "fuji-sd-io-writer-slot$slot").apply {
        isDaemon = true
        start()
    }

    override val backendKind: String get() = delegate.backendKind
    override val capacityBytes: Long get() = delegate.capacityBytes
    override val readOnly: Boolean get() = delegate.readOnly
    override val isOpen: Boolean get() = !closed && delegate.isOpen

    private fun checkFailureLocked() {
        val failure = asyncFailure ?: return
        throw IllegalStateException("Async SD slot $slot background I/O failed: ${failure.message}", failure)
    }

    private fun borrowSlabLocked(): ByteArray =
        if (slabPool.isEmpty()) ByteArray(EXTENT_BYTES) else slabPool.removeLast()

    private fun recycleSlabLocked(buf: ByteArray) {
        if (buf.size == EXTENT_BYTES && slabPool.size < maxSlabPoolCount) {
            slabPool.addLast(buf)
        }
    }

    private fun borrowReadBufLocked(size: Int): ByteArray {
        val iter = readBufPool.iterator()
        while (iter.hasNext()) {
            val candidate = iter.next()
            if (candidate.size == size) {
                iter.remove()
                return candidate
            }
        }
        return ByteArray(size)
    }

    private fun recycleReadBufLocked(buf: ByteArray) {
        if (buf.isNotEmpty() && readBufPool.size < READ_CACHE_SLOTS + 2) {
            readBufPool.addLast(buf)
        }
    }

    private fun getOrCreateDirtySlabLocked(extentId: Long): DirtySlab {
        if (extentId == lastDirtyExtentId) {
            lastDirtySlab?.let { return it }
        }
        var slab = dirtyExtents[extentId]
        if (slab == null) {
            slab = DirtySlab(borrowSlabLocked())
            dirtyExtents[extentId] = slab
        }
        lastDirtyExtentId = extentId
        lastDirtySlab = slab
        return slab
    }

    private fun lookupDirtySlabLocked(extentId: Long): DirtySlab? {
        if (extentId == lastDirtyExtentId) return lastDirtySlab
        val slab = dirtyExtents[extentId]
        if (slab != null) {
            lastDirtyExtentId = extentId
            lastDirtySlab = slab
        }
        return slab
    }

    private fun isDirtyLocked(lba: Long): Boolean {
        val slab = lookupDirtySlabLocked(lba ushr EXTENT_SHIFT) ?: return false
        return slab.isDirty((lba and EXTENT_MASK.toLong()).toInt())
    }

    private fun isInFlightLocked(lba: Long): Boolean =
        inFlightSectorCount > 0 && lba >= inFlightStartLba && lba < inFlightStartLba + inFlightSectorCount

    private fun findReadCacheSlotLocked(lba: Long): ReadCacheSlot? {
        if (activeReadCacheSlots == 0) return null
        for (i in 0 until READ_CACHE_SLOTS) {
            val s = readCacheSlots[i]
            val start = s.startLba
            if (start >= 0L && lba >= start && lba < start + s.sectorCount) {
                s.lastUsedSeq = ++readCacheSeq
                return s
            }
        }
        return null
    }

    private fun patchReadCacheRangeLocked(startLba: Long, sectorCount: Int, src: ByteArray, srcOffBytes: Int) {
        if (activeReadCacheSlots == 0) return
        val endLba = startLba + sectorCount
        for (i in 0 until READ_CACHE_SLOTS) {
            val s = readCacheSlots[i]
            val sStart = s.startLba
            if (sStart < 0L) continue
            val sEnd = sStart + s.sectorCount
            val ovStart = maxOf(startLba, sStart)
            val ovEnd = minOf(endLba, sEnd)
            if (ovStart < ovEnd) {
                val dstOff = ((ovStart - sStart) * SECTOR_BYTES).toInt()
                val sOff = srcOffBytes + ((ovStart - startLba) * SECTOR_BYTES).toInt()
                val len = ((ovEnd - ovStart) * SECTOR_BYTES).toInt()
                System.arraycopy(src, sOff, s.data, dstOff, len)
            }
        }
    }

    private fun invalidateAllReadCacheLocked() {
        for (i in 0 until READ_CACHE_SLOTS) {
            val s = readCacheSlots[i]
            if (s.data.isNotEmpty()) {
                recycleReadBufLocked(s.data)
                s.data = EMPTY_BYTES
            }
            s.startLba = -1L
            s.sectorCount = 0
            s.lastUsedSeq = 0L
        }
        activeReadCacheSlots = 0
    }

    private fun installReadCacheLocked(startLba: Long, sectorCount: Int, data: ByteArray) {
        val endLba = startLba + sectorCount
        // Invalidate any overlapping slots so slots remain pairwise disjoint
        var target: ReadCacheSlot? = null
        var lruSlot = readCacheSlots[0]
        var lruSeq = Long.MAX_VALUE
        for (i in 0 until READ_CACHE_SLOTS) {
            val s = readCacheSlots[i]
            val sStart = s.startLba
            if (sStart >= 0L) {
                val sEnd = sStart + s.sectorCount
                if (startLba < sEnd && endLba > sStart) {
                    recycleReadBufLocked(s.data)
                    s.data = EMPTY_BYTES
                    s.startLba = -1L
                    s.sectorCount = 0
                    s.lastUsedSeq = 0L
                    activeReadCacheSlots--
                    if (target == null) target = s
                    continue
                }
                if (s.lastUsedSeq < lruSeq) {
                    lruSeq = s.lastUsedSeq
                    lruSlot = s
                }
            } else if (target == null) {
                target = s
            }
        }
        val chosen = if (target != null) {
            activeReadCacheSlots++
            target
        } else {
            recycleReadBufLocked(lruSlot.data)
            lruSlot
        }
        chosen.startLba = startLba
        chosen.sectorCount = sectorCount
        chosen.data = data
        chosen.lastUsedSeq = ++readCacheSeq
    }

    private fun signalWriterIfWaitingLocked() {
        if (writerWaiting) {
            writerWaiting = false
            workAvailable.signal()
        }
    }

    private fun writerLoop() {
        while (true) {
            var batchStartLba = -1L
            var batchBuffer: ByteArray? = null
            var batchSectorCount = 0
            var runConsistentFlush = false

            cacheLock.withLock {
                while (dirtySectorCount == 0 && !pendingConsistentFlush && !stopping) {
                    writerBusy = false
                    flushRequested = false
                    if (inFlightSectorCount == 0) {
                        drained.signalAll()
                    }
                    try {
                        writerWaiting = true
                        workAvailable.await()
                    } catch (_: InterruptedException) {
                        if (stopping) break
                    } finally {
                        writerWaiting = false
                    }
                }
                // Brief write-combining window so bursts of 512B sectors coalesce into large sequential writes
                if (dirtySectorCount > 0 && dirtySectorCount < minCoalesceSectors &&
                    !flushRequested && !pendingConsistentFlush && !stopping
                ) {
                    var remainingNanos = COALESCE_WAIT_NANOS
                    while (remainingNanos > 0L && dirtySectorCount > 0 && dirtySectorCount < minCoalesceSectors &&
                        !flushRequested && !pendingConsistentFlush && !stopping
                    ) {
                        try {
                            writerWaiting = true
                            remainingNanos = workAvailable.awaitNanos(remainingNanos)
                        } catch (_: InterruptedException) {
                            if (stopping) break
                        } finally {
                            writerWaiting = false
                        }
                    }
                }
                if (dirtySectorCount > 0) {
                    writerBusy = true
                    val firstEntry = dirtyExtents.firstEntry()
                    var extentId = firstEntry.key
                    var slab: DirtySlab? = firstEntry.value
                    var idx = slab!!.firstDirtyIdx()
                    val startLba = (extentId shl EXTENT_SHIFT) + idx

                    // Measure contiguous run across slabs first (O(1) per 64 KiB slab) so we assemble in 1 pass
                    var runSectors = 0
                    run {
                        var probeExt = extentId
                        var probeSlab: DirtySlab? = slab
                        var probeIdx = idx
                        while (probeSlab != null && runSectors < maxCoalesceSectors) {
                            val r = probeSlab.contiguousDirtyRun(probeIdx, maxCoalesceSectors - runSectors)
                            if (r == 0) break
                            runSectors += r
                            if (probeIdx + r < EXTENT_SECTORS) break
                            probeExt++
                            probeSlab = dirtyExtents[probeExt]
                            probeIdx = 0
                        }
                    }

                    val neededBytes = runSectors * SECTOR_BYTES
                    if (reusableBatchBuffer.size < neededBytes) {
                        reusableBatchBuffer = ByteArray(maxOf(neededBytes, minOf(maxCoalesceBytes, neededBytes * 2)))
                    }
                    val assembled = reusableBatchBuffer

                    var copied = 0
                    while (slab != null && copied < runSectors) {
                        val r = slab.contiguousDirtyRun(idx, runSectors - copied)
                        if (r == 0) break
                        System.arraycopy(slab.data, idx * SECTOR_BYTES, assembled, copied * SECTOR_BYTES, r * SECTOR_BYTES)
                        dirtySectorCount -= slab.clearRange(idx, r)
                        copied += r
                        if (slab.isEmpty()) {
                            dirtyExtents.remove(extentId)
                            if (extentId == lastDirtyExtentId) {
                                lastDirtyExtentId = -1L
                                lastDirtySlab = null
                            }
                            recycleSlabLocked(slab.data)
                        }
                        if (idx + r < EXTENT_SECTORS) break
                        extentId++
                        slab = dirtyExtents[extentId]
                        idx = 0
                    }

                    batchStartLba = startLba
                    batchSectorCount = copied
                    batchBuffer = assembled
                    inFlightStartLba = startLba
                    inFlightSectorCount = copied
                    inFlightBytes = assembled
                    spaceAvailable.signalAll()
                } else if (pendingConsistentFlush) {
                    writerBusy = true
                    pendingConsistentFlush = false
                    runConsistentFlush = true
                } else if (stopping) {
                    writerBusy = false
                    flushRequested = false
                    if (inFlightSectorCount == 0) {
                        drained.signalAll()
                    }
                    return
                }
            }

            if (batchBuffer != null) {
                val batchByteLen = batchSectorCount * SECTOR_BYTES
                var failure: Throwable? = null
                try {
                    delegateIoLock.withLock {
                        if (delegate.isOpen && !delegate.readOnly) {
                            val written = delegate.write(
                                batchStartLba * SECTOR_BYTES,
                                ByteBuffer.wrap(batchBuffer, 0, batchByteLen),
                            )
                            check(written == batchByteLen) { "short async SD coalesced write ($written != $batchByteLen)" }
                        }
                    }
                } catch (err: Throwable) {
                    failure = err
                    logger.log(Level.WARNING, "[SD-ASYNC-IO] Background write failed on slot $slot lba=$batchStartLba sectors=$batchSectorCount", err)
                }

                cacheLock.withLock {
                    inFlightStartLba = -1L
                    inFlightSectorCount = 0
                    inFlightBytes = EMPTY_BYTES
                    cacheEpoch++
                    if (failure != null) {
                        if (asyncFailure == null) asyncFailure = failure
                    } else {
                        // A neighboring read may have prefetched these sectors before writeback.
                        // Publish the committed bytes into any overlapping read-cache slots.
                        patchReadCacheRangeLocked(batchStartLba, batchSectorCount, batchBuffer, 0)
                        coalescedWrites++
                        coalescedSectors += batchSectorCount
                        bytesFlushed += batchByteLen.toLong()
                    }
                    if (dirtySectorCount == 0 && !pendingConsistentFlush) {
                        writerBusy = false
                        drained.signalAll()
                    }
                    spaceAvailable.signalAll()
                }
            } else if (runConsistentFlush) {
                var failure: Throwable? = null
                try {
                    delegateIoLock.withLock {
                        if (delegate.isOpen && !delegate.readOnly) {
                            delegate.flushIfConsistent()
                        }
                    }
                } catch (err: Throwable) {
                    failure = err
                    logger.log(Level.WARNING, "[SD-ASYNC-IO] Background flushIfConsistent failed on slot $slot", err)
                }

                cacheLock.withLock {
                    if (failure != null && asyncFailure == null) {
                        asyncFailure = failure
                    }
                    if (dirtySectorCount == 0 && !pendingConsistentFlush) {
                        writerBusy = false
                        drained.signalAll()
                    }
                }
            }
        }
    }

    private fun readCleanBaseSectorFromDelegate(lba: Long): ByteArray =
        delegateIoLock.withLock { delegate.readSector(lba) }

    private fun readSectorCoherent(lba: Long, requestedBytesHint: Int): ByteArray {
        val out = ByteArray(SECTOR_BYTES)
        readIntoCoherent(lba * SECTOR_BYTES, ByteBuffer.wrap(out), requestedBytesHint)
        return out
    }

    private fun readIntoCoherent(offset: Long, target: ByteBuffer, requestedBytesHint: Int): Int {
        val total = target.remaining()
        checkRange(offset, total.toLong())
        if (total == 0) return 0

        var done = 0
        while (done < total) {
            val pos = offset + done
            val lba = pos / SECTOR_BYTES
            val inSec = (pos % SECTOR_BYTES).toInt()
            val chunk = minOf(total - done, SECTOR_BYTES - inSec)

            var epochBefore = 0L
            var fetchSectors = 0
            var fetchBuf: ByteArray? = null

            cacheLock.withLock {
                checkFailureLocked()
                val extentId = lba ushr EXTENT_SHIFT
                val idx = (lba and EXTENT_MASK.toLong()).toInt()
                val dirtySlab = dirtyExtents[extentId]
                if (dirtySlab != null && dirtySlab.isDirty(idx)) {
                    // Serve contiguous dirty sectors inside this slab in one shot
                    var span = chunk
                    if (inSec == 0 && chunk == SECTOR_BYTES && done + span < total) {
                        val remSectors = (total - done) / SECTOR_BYTES
                        val run = dirtySlab.contiguousDirtyRun(idx, minOf(remSectors, EXTENT_SECTORS - idx))
                        if (run > 1) {
                            span = run * SECTOR_BYTES
                            if (done + span < total && idx + run < EXTENT_SECTORS && dirtySlab.isDirty(idx + run)) {
                                span += minOf(total - (done + span), SECTOR_BYTES)
                            }
                        }
                    }
                    target.put(dirtySlab.data, idx * SECTOR_BYTES + inSec, span)
                    done += span
                    readHits++
                    return@withLock
                }
                if (isInFlightLocked(lba)) {
                    var span = chunk
                    var nextLba = lba + 1L
                    val inFlightEnd = inFlightStartLba + inFlightSectorCount
                    while (done + span < total && nextLba < inFlightEnd && !isDirtyLocked(nextLba)) {
                        span += minOf(total - (done + span), SECTOR_BYTES)
                        nextLba++
                    }
                    val ifOff = ((lba - inFlightStartLba) * SECTOR_BYTES).toInt() + inSec
                    target.put(inFlightBytes, ifOff, span)
                    done += span
                    readHits++
                    return@withLock
                }
                val rcSlot = findReadCacheSlotLocked(lba)
                if (rcSlot != null) {
                    var span = chunk
                    var nextLba = lba + 1L
                    val cacheEnd = rcSlot.startLba + rcSlot.sectorCount
                    while (done + span < total && nextLba < cacheEnd &&
                        !isDirtyLocked(nextLba) && !isInFlightLocked(nextLba)
                    ) {
                        span += minOf(total - (done + span), SECTOR_BYTES)
                        nextLba++
                    }
                    val cacheOff = ((lba - rcSlot.startLba) * SECTOR_BYTES).toInt() + inSec
                    target.put(rcSlot.data, cacheOff, span)
                    done += span
                    readHits++
                    return@withLock
                }

                readMisses++
                epochBefore = cacheEpoch
                val maxRemainingSectors = ((capacityBytes - lba * SECTOR_BYTES) / SECTOR_BYTES).coerceAtLeast(1L)
                val isSequential = (lba == lastReadMissEndLba) || (findReadCacheSlotLocked(lba - 1L) != null)
                val desiredBytes = when {
                    isSequential || requestedBytesHint >= 4096 || (total - done) >= 4096 -> readAheadBytes
                    else -> RANDOM_READ_PREFETCH_BYTES
                }
                fetchSectors = minOf((desiredBytes / SECTOR_BYTES).toLong(), maxRemainingSectors).toInt().coerceAtLeast(1)
                fetchBuf = borrowReadBufLocked(fetchSectors * SECTOR_BYTES)
            }

            if (fetchSectors == 0) {
                continue
            }

            // Read-ahead fetch from delegate OUTSIDE cacheLock
            val fetchBytes = fetchSectors * SECTOR_BYTES
            val fetched = fetchBuf!!
            delegateIoLock.withLock {
                val readCount = delegate.read(lba * SECTOR_BYTES, ByteBuffer.wrap(fetched, 0, fetchBytes))
                check(readCount == fetchBytes) { "short SD read-ahead ($readCount != $fetchBytes)" }
            }

            // Re-acquire cacheLock and verify epoch before installing read-ahead cache
            var retry = false
            cacheLock.withLock {
                checkFailureLocked()
                if (cacheEpoch == epochBefore) {
                    installReadCacheLocked(lba, fetchSectors, fetched)
                    lastReadMissEndLba = lba + fetchSectors
                    // lba itself is guaranteed clean (cacheEpoch unchanged), extend only over verified-clean sectors
                    var span = chunk
                    var nextLba = lba + 1L
                    val fetchEnd = lba + fetchSectors
                    while (done + span < total && nextLba < fetchEnd &&
                        !isDirtyLocked(nextLba) && !isInFlightLocked(nextLba)
                    ) {
                        span += minOf(total - (done + span), SECTOR_BYTES)
                        nextLba++
                    }
                    target.put(fetched, inSec, span)
                    done += span
                } else {
                    recycleReadBufLocked(fetched)
                    val extentId = lba ushr EXTENT_SHIFT
                    val idx = (lba and EXTENT_MASK.toLong()).toInt()
                    val dirtySlab = dirtyExtents[extentId]
                    if (dirtySlab != null && dirtySlab.isDirty(idx)) {
                        target.put(dirtySlab.data, idx * SECTOR_BYTES + inSec, chunk)
                        done += chunk
                    } else if (isInFlightLocked(lba)) {
                        val ifOff = ((lba - inFlightStartLba) * SECTOR_BYTES).toInt() + inSec
                        target.put(inFlightBytes, ifOff, chunk)
                        done += chunk
                    } else {
                        retry = true
                    }
                }
            }
            if (retry) {
                continue
            }
        }
        return done
    }

    override fun read(offset: Long, target: ByteBuffer): Int =
        readIntoCoherent(offset, target, target.remaining())

    override fun readSector(sectorIndex: Long): ByteArray {
        checkRange(sectorIndex * SECTOR_BYTES, SECTOR_BYTES.toLong())
        return readSectorCoherent(sectorIndex, SECTOR_BYTES)
    }

    override fun write(offset: Long, source: ByteBuffer): Int {
        require(!readOnly) { "SD slot write-protected" }
        val total = source.remaining()
        checkRange(offset, total.toLong())
        if (total == 0) return 0

        var done = 0
        while (done < total) {
            val pos = offset + done
            val lba = pos / SECTOR_BYTES
            val inSec = (pos % SECTOR_BYTES).toInt()
            val chunk = minOf(total - done, SECTOR_BYTES - inSec)

            if (inSec == 0 && chunk == SECTOR_BYTES) {
                // Whole-sector fast path: bulk-copy directly into pooled 64 KiB DirtySlabs (zero per-sector alloc!)
                val remainingWhole = (total - done) / SECTOR_BYTES
                val batchMax = minOf(remainingWhole, maxOf(1, maxDirtySectors / 4)).coerceAtLeast(1)
                cacheLock.withLock {
                    checkFailureLocked()
                    while (dirtySectorCount + inFlightSectorCount >= maxDirtySectors && !stopping) {
                        backpressureWaits++
                        signalWriterIfWaitingLocked()
                        spaceAvailable.await()
                        checkFailureLocked()
                    }
                    val wasEmpty = dirtySectorCount == 0
                    var writtenSectors = 0
                    while (writtenSectors < batchMax) {
                        val curLba = lba + writtenSectors
                        val extentId = curLba ushr EXTENT_SHIFT
                        val idx = (curLba and EXTENT_MASK.toLong()).toInt()
                        val run = minOf(batchMax - writtenSectors, EXTENT_SECTORS - idx)
                        val slab = getOrCreateDirtySlabLocked(extentId)
                        val byteOff = idx * SECTOR_BYTES
                        val byteLen = run * SECTOR_BYTES
                        source.get(slab.data, byteOff, byteLen)
                        dirtySectorCount += slab.markRangeDirty(idx, run)
                        patchReadCacheRangeLocked(curLba, run, slab.data, byteOff)
                        writtenSectors += run
                    }
                    cacheEpoch++
                    if (wasEmpty || dirtySectorCount >= minCoalesceSectors) {
                        signalWriterIfWaitingLocked()
                    }
                }
                done += batchMax * SECTOR_BYTES
            } else {
                // Partial-sector read-modify-write
                val patchBytes = ByteArray(chunk)
                source.get(patchBytes, 0, chunk)
                var baseSector: ByteArray? = null
                while (true) {
                    var needDelegateRead = false
                    cacheLock.withLock {
                        checkFailureLocked()
                        val extentId = lba ushr EXTENT_SHIFT
                        val idx = (lba and EXTENT_MASK.toLong()).toInt()
                        val alreadyDirty = dirtyExtents[extentId]?.isDirty(idx) == true
                        while (dirtySectorCount + inFlightSectorCount >= maxDirtySectors && !alreadyDirty && !stopping) {
                            backpressureWaits++
                            workAvailable.signal()
                            spaceAvailable.await()
                            checkFailureLocked()
                        }
                        val slab = dirtyExtents[extentId]
                        if (slab != null && slab.isDirty(idx)) {
                            val byteOff = idx * SECTOR_BYTES
                            System.arraycopy(patchBytes, 0, slab.data, byteOff + inSec, chunk)
                            patchReadCacheRangeLocked(lba, 1, slab.data, byteOff)
                            cacheEpoch++
                            workAvailable.signal()
                            return@withLock
                        }
                        val baseSrc: ByteArray?
                        val baseOff: Int
                        if (isInFlightLocked(lba)) {
                            baseSrc = inFlightBytes
                            baseOff = ((lba - inFlightStartLba) * SECTOR_BYTES).toInt()
                        } else {
                            val rc = findReadCacheSlotLocked(lba)
                            if (rc != null) {
                                baseSrc = rc.data
                                baseOff = ((lba - rc.startLba) * SECTOR_BYTES).toInt()
                            } else if (baseSector != null) {
                                baseSrc = baseSector
                                baseOff = 0
                            } else {
                                baseSrc = null
                                baseOff = 0
                            }
                        }
                        if (baseSrc != null) {
                            val targetSlab = getOrCreateDirtySlabLocked(extentId)
                            val byteOff = idx * SECTOR_BYTES
                            System.arraycopy(baseSrc, baseOff, targetSlab.data, byteOff, SECTOR_BYTES)
                            System.arraycopy(patchBytes, 0, targetSlab.data, byteOff + inSec, chunk)
                            dirtySectorCount += targetSlab.markRangeDirty(idx, 1)
                            patchReadCacheRangeLocked(lba, 1, targetSlab.data, byteOff)
                            cacheEpoch++
                            workAvailable.signal()
                            return@withLock
                        } else {
                            needDelegateRead = true
                        }
                    }
                    if (!needDelegateRead) break
                    baseSector = readCleanBaseSectorFromDelegate(lba)
                }
                done += chunk
            }
        }
        return done
    }

    override fun writeSector(sectorIndex: Long, sectorBytes: ByteArray) {
        require(!readOnly) { "SD slot write-protected" }
        require(sectorBytes.size == SECTOR_BYTES)
        checkRange(sectorIndex * SECTOR_BYTES, SECTOR_BYTES.toLong())
        val extentId = sectorIndex ushr EXTENT_SHIFT
        val idx = (sectorIndex and EXTENT_MASK.toLong()).toInt()
        cacheLock.withLock {
            checkFailureLocked()
            val alreadyDirty = dirtyExtents[extentId]?.isDirty(idx) == true
            while (dirtySectorCount + inFlightSectorCount >= maxDirtySectors && !alreadyDirty && !stopping) {
                backpressureWaits++
                workAvailable.signal()
                spaceAvailable.await()
                checkFailureLocked()
            }
            val wasEmpty = dirtySectorCount == 0
            val slab = getOrCreateDirtySlabLocked(extentId)
            val byteOff = idx * SECTOR_BYTES
            System.arraycopy(sectorBytes, 0, slab.data, byteOff, SECTOR_BYTES)
            dirtySectorCount += slab.markRangeDirty(idx, 1)
            patchReadCacheRangeLocked(sectorIndex, 1, slab.data, byteOff)
            cacheEpoch++
            if (wasEmpty || dirtySectorCount >= minCoalesceSectors) {
                signalWriterIfWaitingLocked()
            }
        }
    }

    override fun canWrite(): Boolean = delegateIoLock.withLock { delegate.canWrite() }

    override fun setReadOnly(newReadOnly: Boolean) {
        if (newReadOnly) {
            flush()
        }
        delegateIoLock.withLock {
            delegate.setReadOnly(newReadOnly)
        }
        cacheLock.withLock {
            invalidateAllReadCacheLocked()
            cacheEpoch++
        }
    }

    override fun flush() {
        while (true) {
            cacheLock.withLock {
                checkFailureLocked()
                pendingConsistentFlush = false
                if (dirtySectorCount == 0 && inFlightSectorCount == 0 && !writerBusy) {
                    syncFlushCount++
                    return@withLock
                }
                flushRequested = true
                workAvailable.signal()
                while ((dirtySectorCount > 0 || inFlightSectorCount > 0 || writerBusy) && asyncFailure == null) {
                    drained.await()
                }
                flushRequested = false
                checkFailureLocked()
                syncFlushCount++
            }
            break
        }
        delegateIoLock.withLock {
            if (delegate.isOpen && !delegate.readOnly) {
                delegate.flush()
            }
        }
    }

    override fun flushIfConsistent() {
        if (readOnly) return
        cacheLock.withLock {
            checkFailureLocked()
            pendingConsistentFlush = true
            workAvailable.signal()
        }
    }

    override fun invalidateDigestCache() {
        delegateIoLock.withLock { delegate.invalidateDigestCache() }
    }

    override fun computeLogicalSha256(
        sectorOverrides: Map<Long, ByteArray>,
        baselineSectors: Map<Long, ByteArray>,
    ): String {
        flush()
        return delegateIoLock.withLock {
            delegate.computeLogicalSha256(sectorOverrides, baselineSectors)
        }
    }

    override fun diagnostics(): Map<String, Any?> {
        val base = delegateIoLock.withLock { delegate.diagnostics() }
        val asyncStats = cacheLock.withLock {
            linkedMapOf<String, Any?>(
                "asyncIo" to true,
                "cacheDirtySectors" to (dirtySectorCount + inFlightSectorCount),
                "cacheMaxDirtyBytes" to maxDirtyBytes,
                "cacheReadAheadBytes" to readAheadBytes,
                "cacheReadHits" to readHits,
                "cacheReadMisses" to readMisses,
                "cacheCoalescedWrites" to coalescedWrites,
                "cacheCoalescedSectors" to coalescedSectors,
                "cacheBytesFlushed" to bytesFlushed,
                "cacheBackpressureWaits" to backpressureWaits,
                "cacheSyncFlushes" to syncFlushCount,
            )
        }
        return base + asyncStats
    }

    override fun close() {
        if (closed) return
        var closeFailure: Throwable? = null
        try {
            flush()
        } catch (err: Throwable) {
            closeFailure = err
        } finally {
            cacheLock.withLock {
                stopping = true
                workAvailable.signalAll()
            }
            runCatching { writerThread.join(10_000L) }
            delegateIoLock.withLock {
                runCatching { delegate.close() }.onFailure { if (closeFailure == null) closeFailure = it }
            }
            cacheLock.withLock {
                dirtyExtents.clear()
                dirtySectorCount = 0
                lastDirtyExtentId = -1L
                lastDirtySlab = null
                slabPool.clear()
                inFlightStartLba = -1L
                inFlightSectorCount = 0
                inFlightBytes = EMPTY_BYTES
                reusableBatchBuffer = EMPTY_BYTES
                invalidateAllReadCacheLocked()
                readBufPool.clear()
                closed = true
                if (closeFailure == null) closeFailure = asyncFailure
            }
        }
        closeFailure?.let { throw it }
    }
}

private val EMPTY_BYTES = ByteArray(0)
