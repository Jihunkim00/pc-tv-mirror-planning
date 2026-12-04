package com.pctvmirror.tv

import kotlin.io.path.createTempDirectory
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertTrue

class FramePacingTraceTest {
    @Test
    fun missingOrDeniedDestinationLeavesRecordingDisabled() {
        val trace = FramePacingTrace()
        trace.start(10)
        trace.record("receive", 20)
        trace.finish(30)
        assertFalse(trace.enabled)

        trace.configure { throw SecurityException("Storage denied") }
        trace.start(40)
        trace.record("receive", 50)
        trace.finish(60)
        assertFalse(trace.enabled)
    }

    @Test
    fun failedWriteAllowsSubsequentSessionToRecord() {
        val directory = createTempDirectory().toFile()
        val file = directory.resolve("pacing.csv")
        try {
            val trace = FramePacingTrace()
            trace.configure { directory }
            trace.start(10)
            trace.record("receive", 20)
            trace.finish(30)
            assertFalse(trace.enabled)

            trace.configure { file }
            trace.start(40)
            assertTrue(trace.enabled)
            trace.record("receive", 50, ptsUs = 100)
            trace.record("receiverDrop", 55, ptsUs = 90, sequenceNumber = 7,
                dropReason = DecoderDropReason.INVALID_INPUT)
            trace.finish(60)
            assertFalse(trace.enabled)
            assertEquals(
                listOf(
                    "stage,atUs,ptsUs,queueDepth,value,sequenceNumber,dropReason",
                    "traceStart,40,-1,-1,-1,-1,",
                    "receive,50,100,-1,-1,-1,",
                    "receiverDrop,55,90,-1,-1,7,INVALID_INPUT",
                    "traceEnd,60,-1,-1,0,-1,",
                ),
                file.readLines(),
            )
        } finally {
            file.delete()
            directory.delete()
        }
    }
}
