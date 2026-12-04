package com.pctvmirror.tv

import java.io.File
import java.io.IOException

// Only the local measurement harness enables this. Write the bounded snapshot
// on disconnect, outside both the decoder lock and the recording lock.
internal class FramePacingTrace {
    @Volatile
    private var destination: File? = null

    @Volatile
    private var samples: Samples? = null
    private val lock = Any()
    val enabled: Boolean get() = samples != null

    fun configure(resolveDestination: () -> File?) {
        destination = try {
            resolveDestination()
        } catch (_: RuntimeException) {
            null
        } catch (_: OutOfMemoryError) {
            null
        }
    }

    fun start(atUs: Long) {
        val file = destination ?: return
        synchronized(lock) {
            samples = try {
                Samples(file, atUs)
            } catch (_: OutOfMemoryError) {
                null
            }
        }
    }

    fun record(
        stage: String,
        atUs: Long,
        ptsUs: Long = -1,
        queueDepth: Int = -1,
        value: Long = -1,
        sequenceNumber: Long = -1,
        dropReason: DecoderDropReason? = null,
    ) {
        if (samples == null) return
        synchronized(lock) {
            val data = samples ?: return
            if (data.size == CAPACITY) {
                data.overflow++
                return
            }
            val index = data.size++
            data.stages[index] = stage
            data.timesUs[index] = atUs
            data.ptsUs[index] = ptsUs
            data.queueDepths[index] = queueDepth
            data.values[index] = value
            data.sequenceNumbers[index] = sequenceNumber
            data.dropReasons[index] = dropReason
        }
    }

    fun finish(atUs: Long) {
        val data = synchronized(lock) {
            val current = samples ?: return
            samples = null
            current
        }
        try {
            data.file.bufferedWriter().use { writer ->
                writer.appendLine("stage,atUs,ptsUs,queueDepth,value,sequenceNumber,dropReason")
                writer.appendLine("traceStart,${data.startedUs},-1,-1,-1,-1,")
                repeat(data.size) { index ->
                    writer.appendLine(
                        "${data.stages[index]},${data.timesUs[index]},${data.ptsUs[index]}," +
                            "${data.queueDepths[index]},${data.values[index]}," +
                            "${data.sequenceNumbers[index]},${data.dropReasons[index]?.name.orEmpty()}",
                    )
                }
                writer.appendLine("traceEnd,$atUs,-1,-1,${data.overflow},-1,")
            }
        } catch (_: IOException) {
            // The harness treats missing or incomplete output as unavailable.
        } catch (_: SecurityException) {
            // Storage access may be revoked while the session is active.
        } catch (_: OutOfMemoryError) {
            // Writing this optional trace must not prevent session cleanup.
        }
    }

    private class Samples(val file: File, val startedUs: Long) {
        val stages = arrayOfNulls<String>(CAPACITY)
        val timesUs = LongArray(CAPACITY)
        val ptsUs = LongArray(CAPACITY)
        val queueDepths = IntArray(CAPACITY)
        val values = LongArray(CAPACITY)
        val sequenceNumbers = LongArray(CAPACITY)
        val dropReasons = arrayOfNulls<DecoderDropReason>(CAPACITY)
        var size = 0
        var overflow = 0L
    }

    private companion object {
        const val CAPACITY = 65_536
    }
}
