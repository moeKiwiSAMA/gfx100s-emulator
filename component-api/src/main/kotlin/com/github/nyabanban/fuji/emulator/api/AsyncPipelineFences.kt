package com.github.nyabanban.fuji.emulator.api

import java.util.ArrayDeque
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock

/**
 * Lightweight, zero-overhead off-owner async pipeline lanes (ISP, Scaler, VGlib) for relaxed
 * continuous live-view / movie recording sessions.
 *
 * Each lane is a single lazy-started daemon FIFO worker thread so intra-lane ordering is preserved
 * automatically and idle [awaitIsp]/[awaitScaler]/[awaitVglib] checks cost a single volatile read (~1 ns).
 * Strict / unit-test paths never submit to these lanes and never spawn threads.
 */
object AsyncPipelineFences {
    private class FifoLane(private val threadName: String) {
        private class Entry(
            val task: Runnable,
            val ticket: Long,
            val srcBase: Long,
            val srcEnd: Long,
            val dstBase: Long = -1L,
            val dstEnd: Long = -1L,
        ) {
            fun overlaps(addr: Long, end: Long): Boolean {
                if (srcBase < 0L || (addr < srcEnd && end > srcBase)) return true
                return dstBase >= 0L && addr < dstEnd && end > dstBase
            }
        }

        private val lock = ReentrantLock()
        private val hasWork = lock.newCondition()
        private val drained = lock.newCondition()
        private val queue = ArrayDeque<Entry>()
        private val pendingCount = AtomicInteger(0)

        @Volatile
        private var submittedSeq: Long = 0L

        @Volatile
        private var completedSeq: Long = 0L

        private var waiterCount: Int = 0
        private var runningEntry: Entry? = null

        @Volatile
        private var failed: Throwable? = null

        @Volatile
        private var worker: Thread? = null

        fun thread(): Thread {
            worker?.let { return it }
            return lock.withLock {
                worker ?: Thread(::loop, threadName).apply {
                    isDaemon = true
                    start()
                    worker = this
                }
            }
        }

        fun isBusy(): Boolean = pendingCount.get() != 0

        fun currentTicket(): Long = submittedSeq

        fun submit(task: Runnable): Long {
            thread()
            pendingCount.incrementAndGet()
            return lock.withLock {
                val ticket = ++submittedSeq
                queue.addLast(Entry(task, ticket, -1L, -1L))
                hasWork.signal()
                ticket
            }
        }

        fun submitWithSrcRange(srcBase: Long, srcSpan: Long, task: Runnable): Long =
            submitWithRanges(srcBase, srcSpan, -1L, 0L, task)

        fun submitWithRanges(
            srcBase: Long,
            srcSpan: Long,
            dstBase: Long = -1L,
            dstSpan: Long = 0L,
            task: Runnable,
        ): Long {
            thread()
            pendingCount.incrementAndGet()
            val resolvedDstBase = if (dstBase >= 0L && dstSpan > 0L) dstBase else -1L
            val resolvedDstEnd = if (resolvedDstBase >= 0L) dstBase + dstSpan else -1L
            return lock.withLock {
                val ticket = ++submittedSeq
                queue.addLast(Entry(task, ticket, srcBase, srcBase + srcSpan, resolvedDstBase, resolvedDstEnd))
                hasWork.signal()
                ticket
            }
        }

        fun awaitTicket(ticket: Long) {
            if (ticket <= 0L || completedSeq >= ticket) {
                val err = failed
                if (err != null) {
                    failed = null
                    throw err
                }
                return
            }
            if (Thread.currentThread() === worker) return
            lock.withLock {
                waiterCount++
                try {
                    while (completedSeq < ticket) {
                        drained.awaitUninterruptibly()
                    }
                } finally {
                    waiterCount--
                }
            }
            val err = failed
            if (err != null) {
                failed = null
                throw err
            }
        }

        fun overlappingTicket(addr: Long, span: Long): Long {
            if (pendingCount.get() == 0) return 0L
            val end = addr + span
            return lock.withLock {
                var maxT = 0L
                val cur = runningEntry
                if (cur != null && cur.overlaps(addr, end) && cur.ticket > maxT) {
                    maxT = cur.ticket
                }
                for (e in queue) {
                    if (e.overlaps(addr, end) && e.ticket > maxT) {
                        maxT = e.ticket
                    }
                }
                maxT
            }
        }

        fun awaitIfOverlapping(addr: Long, span: Long) {
            val targetTicket = overlappingTicket(addr, span)
            if (targetTicket > 0L) {
                awaitTicket(targetTicket)
            }
        }

        fun await() {
            if (pendingCount.get() == 0) {
                val err = failed
                if (err != null) {
                    failed = null
                    throw err
                }
                return
            }
            // Prevent self-deadlock if a lane recursively invokes await on itself.
            if (Thread.currentThread() === worker) return
            lock.withLock {
                waiterCount++
                try {
                    while (pendingCount.get() != 0) {
                        drained.awaitUninterruptibly()
                    }
                } finally {
                    waiterCount--
                }
            }
            val err = failed
            if (err != null) {
                failed = null
                throw err
            }
        }

        private fun loop() {
            while (true) {
                val entry: Entry = lock.withLock {
                    while (queue.isEmpty()) {
                        hasWork.awaitUninterruptibly()
                    }
                    queue.removeFirst().also { runningEntry = it }
                }
                try {
                    entry.task.run()
                } catch (t: Throwable) {
                    if (failed == null) failed = t
                } finally {
                    pendingCount.decrementAndGet()
                    lock.withLock {
                        runningEntry = null
                        completedSeq = entry.ticket
                        if (waiterCount > 0) {
                            drained.signalAll()
                        }
                    }
                }
            }
        }
    }

    private val ispLane = FifoLane("fuji-isp-worker")
    private val scalerE000Lane = FifoLane("fuji-scaler-e000")
    private val scalerF000Lane = FifoLane("fuji-scaler-f000")
    private val vglibLane = FifoLane("fuji-vglib-worker")

    fun ispThread(): Thread = ispLane.thread()
    fun isIspBusy(): Boolean = ispLane.isBusy()
    fun currentIspTicket(): Long = ispLane.currentTicket()
    fun submitIsp(task: Runnable) { ispLane.submit(task) }
    fun submitIspWithTicket(task: Runnable): Long = ispLane.submit(task)
    fun awaitIsp() = ispLane.await()
    fun awaitIspTicket(ticket: Long) = ispLane.awaitTicket(ticket)

    fun scalerE000Thread(): Thread = scalerE000Lane.thread()
    fun isScalerE000Busy(): Boolean = scalerE000Lane.isBusy()
    fun currentScalerE000Ticket(): Long = scalerE000Lane.currentTicket()
    fun submitScalerE000(srcBase: Long, srcSpan: Long, task: Runnable) { scalerE000Lane.submitWithSrcRange(srcBase, srcSpan, task) }
    fun submitScalerE000(srcBase: Long, srcSpan: Long, dstBase: Long, dstSpan: Long, task: Runnable) {
        scalerE000Lane.submitWithRanges(srcBase, srcSpan, dstBase, dstSpan, task)
    }
    fun overlappingScalerE000Ticket(addr: Long, span: Long): Long = scalerE000Lane.overlappingTicket(addr, span)
    fun awaitScalerE000IfOverlapping(addr: Long, span: Long) = scalerE000Lane.awaitIfOverlapping(addr, span)
    fun awaitScalerE000() = scalerE000Lane.await()
    fun awaitScalerE000Ticket(ticket: Long) = scalerE000Lane.awaitTicket(ticket)

    fun scalerF000Thread(): Thread = scalerF000Lane.thread()
    fun isScalerF000Busy(): Boolean = scalerF000Lane.isBusy()
    fun currentScalerF000Ticket(): Long = scalerF000Lane.currentTicket()
    fun submitScalerF000(srcBase: Long, srcSpan: Long, task: Runnable) { scalerF000Lane.submitWithSrcRange(srcBase, srcSpan, task) }
    fun submitScalerF000(srcBase: Long, srcSpan: Long, dstBase: Long, dstSpan: Long, task: Runnable) {
        scalerF000Lane.submitWithRanges(srcBase, srcSpan, dstBase, dstSpan, task)
    }
    fun overlappingScalerF000Ticket(addr: Long, span: Long): Long = scalerF000Lane.overlappingTicket(addr, span)
    fun awaitScalerF000() = scalerF000Lane.await()
    fun awaitScalerF000Ticket(ticket: Long) = scalerF000Lane.awaitTicket(ticket)

    fun awaitScalerIfOverlapping(addr: Long, span: Long) {
        scalerE000Lane.awaitIfOverlapping(addr, span)
        scalerF000Lane.awaitIfOverlapping(addr, span)
    }

    fun awaitScaler() {
        scalerE000Lane.await()
        scalerF000Lane.await()
    }

    fun vglibThread(): Thread = vglibLane.thread()
    fun isVglibBusy(): Boolean = vglibLane.isBusy()
    fun currentVglibTicket(): Long = vglibLane.currentTicket()
    fun submitVglib(task: Runnable) { vglibLane.submit(task) }
    fun awaitVglib() = vglibLane.await()
    fun awaitVglibTicket(ticket: Long) = vglibLane.awaitTicket(ticket)

    fun awaitAll() {
        ispLane.await()
        scalerE000Lane.await()
        scalerF000Lane.await()
        vglibLane.await()
    }
}
