package com.github.nyabanban.fuji.emulator.runtime

import java.util.concurrent.CompletableFuture
import java.util.concurrent.ConcurrentLinkedQueue
import java.util.concurrent.RejectedExecutionException
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.locks.LockSupport

/** A single owner for CPU, hardware and control mutations. Backpressure is explicit. */
class OwnerLoop(private val capacity: Int = 1024) : AutoCloseable {
    private val queue = ConcurrentLinkedQueue<Runnable>()
    @Volatile private var running = true
    @Volatile private var lastHeartbeatNanos = System.nanoTime()
    @Volatile var ownerThreadTuningFlags: Int = 0
        private set
    private val pendingCount = AtomicInteger(0)
    private val parked = AtomicBoolean(false)
    private val lock = Any()
    @Volatile var onExternalSubmit: (() -> Unit)? = null
    private val thread = Thread.ofPlatform().name("emulation-owner").start {
        ownerThreadTuningFlags = NativeOsScheduler.tuneCurrentThread(NativeOsScheduler.ThreadRole.OWNER_LOOP)
        while (running || !queue.isEmpty()) {
            val task = pollAdaptive() ?: continue
            pendingCount.decrementAndGet()
            task.run()
            lastHeartbeatNanos = System.nanoTime()
        }
    }

    /**
     * Adaptive spin-before-park dequeue: avoids kernel futex / `Unsafe.park` stalls on rapid
     * runner-thread slice handoffs while still parking at 0% CPU once idle for >200 us.
     */
    private fun pollAdaptive(): Runnable? {
        queue.poll()?.let { return it }
        if (!running) return queue.poll()
        var spins = 0
        val spinStart = System.nanoTime()
        while (spins < ADAPTIVE_SPIN_MAX) {
            Thread.onSpinWait()
            queue.poll()?.let { return it }
            if (!running) return queue.poll()
            spins++
            if ((spins and 255) == 0 && (System.nanoTime() - spinStart) >= ADAPTIVE_SPIN_NANOS) {
                break
            }
        }
        lastHeartbeatNanos = System.nanoTime()
        parked.set(true)
        // Dekker re-check after publishing parked=true prevents any lost wakeup.
        queue.poll()?.let {
            parked.set(false)
            return it
        }
        if (!running) {
            parked.set(false)
            return queue.poll()
        }
        LockSupport.parkNanos(IDLE_PARK_NANOS)
        parked.set(false)
        lastHeartbeatNanos = System.nanoTime()
        return queue.poll()
    }

    val isRunning: Boolean get() = running
    val ownerThread: Thread get() = thread
    val heartbeatNanos: Long get() = lastHeartbeatNanos
    fun hasPending(): Boolean = pendingCount.get() > 0
    fun drainQueued() {
        requireOwner()
        while (true) {
            val task = queue.poll() ?: break
            pendingCount.decrementAndGet()
            task.run()
        }
    }
    fun <T> submit(action: () -> T): CompletableFuture<T> = submitInternal(action, notifyExternal = true)

    /**
     * Submits a stepping slice from the emulation runner loop without invoking [onExternalSubmit].
     * Prevents interactive [RealTimePacer] self-wake when the runner thread submits its own step batches.
     */
    fun <T> submitRunnerSlice(action: () -> T): CompletableFuture<T> = submitInternal(action, notifyExternal = false)

    private fun <T> submitInternal(action: () -> T, notifyExternal: Boolean): CompletableFuture<T> {
        val result = CompletableFuture<T>()
        if (Thread.currentThread() === thread) {
            try { result.complete(action()) } catch (error: Throwable) { result.completeExceptionally(error) }
        } else {
            val accepted: Boolean
            synchronized(lock) {
                if (!running || pendingCount.get() >= capacity) {
                    accepted = false
                } else {
                    pendingCount.incrementAndGet()
                    queue.add(Runnable {
                        try { result.complete(action()) } catch (error: Throwable) { result.completeExceptionally(error) }
                    })
                    accepted = true
                }
            }
            if (!accepted) {
                result.completeExceptionally(RejectedExecutionException("emulation control queue unavailable"))
            } else {
                if (parked.get() && parked.compareAndSet(true, false)) {
                    LockSupport.unpark(thread)
                }
                if (notifyExternal) onExternalSubmit?.invoke()
            }
        }
        return result
    }
    fun requireOwner() { check(Thread.currentThread() === thread) { "hardware access outside emulation owner" } }
    override fun close() {
        synchronized(lock) { running = false }
        parked.set(false)
        LockSupport.unpark(thread)
        if (Thread.currentThread() !== thread) thread.join()
    }

    companion object {
        private const val ADAPTIVE_SPIN_MAX = 4096
        private const val ADAPTIVE_SPIN_NANOS = 200_000L
        private const val IDLE_PARK_NANOS = 50_000_000L
    }
}
