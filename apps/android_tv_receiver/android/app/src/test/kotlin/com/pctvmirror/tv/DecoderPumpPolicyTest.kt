package com.pctvmirror.tv

import java.nio.ByteBuffer
import kotlin.test.Test
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertTrue
import kotlin.test.fail

class DecoderPumpPolicyTest {
    @Test
    fun validAcquiredBufferIsFilledAndSubmittedOnce() {
        val payload = byteArrayOf(1, 2)
        val buffer = ByteBuffer.allocate(2)
        var submissions = 0

        assertTrue(submitOwnedCodecInput(payload, { buffer }, { submissions++ }) { _, _ ->
            fail("A valid submission must keep the codec.")
        })

        assertEquals(1, submissions)
        assertContentEquals(payload, buffer.array())
    }

    @Test
    fun missingAndUndersizedBuffersRetireWithoutSubmitting() {
        for (buffer in listOf(null, ByteBuffer.allocate(1))) {
            val failures = mutableListOf<DecoderDropReason>()
            assertFalse(submitOwnedCodecInput(byteArrayOf(1, 2), { buffer }, {
                fail("An invalid buffer must never be submitted.")
            }) { reason, _ -> failures.add(reason) })
            assertEquals(listOf(DecoderDropReason.INVALID_INPUT), failures)
        }
    }

    @Test
    fun emptyPayloadDoesNotSubmitAnAcquiredIndex() {
        assertFalse(submitOwnedCodecInput(byteArrayOf(), { ByteBuffer.allocate(2) }, {
            fail("An empty access unit must never be submitted.")
        }) { reason, _ -> assertEquals(DecoderDropReason.INVALID_INPUT, reason) })
    }

    @Test
    fun bufferLookupAndCopyFailuresRetireTheCodecWithoutSubmitting() {
        val lookups = listOf<() -> ByteBuffer?>(
            { throw IllegalStateException("Input buffer unavailable") },
            { ByteBuffer.allocate(2).asReadOnlyBuffer() },
        )
        for (getInput in lookups) {
            val failures = mutableListOf<DecoderDropReason>()
            assertFalse(submitOwnedCodecInput(byteArrayOf(1), getInput, {
                fail("A lookup or copy failure must never submit the index.")
            }) { reason, _ -> failures.add(reason) })
            assertEquals(listOf(DecoderDropReason.CODEC_ERROR), failures)
        }
    }

    @Test
    fun submissionFailureRetiresTheCodecInsteadOfRetryingTheIndex() {
        var attempts = 0
        val failures = mutableListOf<DecoderDropReason>()
        assertFalse(submitOwnedCodecInput(byteArrayOf(1), { ByteBuffer.allocate(2) }, {
            attempts++
            throw IllegalStateException("queueInputBuffer failed")
        }) { reason, _ -> failures.add(reason) })

        assertEquals(1, attempts)
        assertEquals(listOf(DecoderDropReason.CODEC_ERROR), failures)
    }

    private data class TestAccessUnit(
        val name: String,
        val ptsUs: Long,
    )

    @Test
    fun fifoOrderAndPtsArePreserved() {
        val queue = DecoderAccessUnitQueue<TestAccessUnit>(4)
        val first = TestAccessUnit("A", 100)
        val second = TestAccessUnit("B", 200)
        val third = TestAccessUnit("C", 300)

        assertTrue(queue.addLast(first))
        assertTrue(queue.addLast(second))
        assertTrue(queue.addLast(third))
        assertTrue(queue.firstOrNull() === first)
        assertEquals(100, queue.firstOrNull()?.ptsUs)

        assertTrue(queue.removeHeadIf(first))
        assertTrue(queue.firstOrNull() === second)
        assertTrue(queue.removeHeadIf(second))
        assertTrue(queue.firstOrNull() === third)
        assertTrue(queue.removeHeadIf(third))
        assertTrue(queue.isEmpty())
    }

    @Test
    fun unavailableInputKeepsTheFifoHead() {
        val queue = DecoderAccessUnitQueue<TestAccessUnit>(4)
        val first = TestAccessUnit("A", 100)
        queue.addLast(first)

        // A failed dequeue does not call removeHeadIf.
        assertTrue(queue.firstOrNull() === first)
        assertEquals(1, queue.size)
    }

    @Test
    fun successfulInputRemovesOnlyTheCommittedHead() {
        val queue = DecoderAccessUnitQueue<TestAccessUnit>(4)
        val first = TestAccessUnit("A", 100)
        val second = TestAccessUnit("B", 200)
        queue.addLast(first)
        queue.addLast(second)

        assertTrue(queue.removeHeadIf(first))
        assertEquals(1, queue.size)
        assertTrue(queue.firstOrNull() === second)
    }

    @Test
    fun pumpBudgetBoundsEachBurst() {
        val budget = DecoderPumpBudget(maxInputsPerPump = 8, maxOutputsPerPump = 8)

        repeat(10) {
            if (budget.canQueueInput()) {
                budget.recordInputQueued()
            }
            if (budget.canReleaseOutput()) {
                budget.recordOutputReleased()
            }
        }

        assertEquals(8, budget.inputsQueued)
        assertEquals(8, budget.outputsReleased)
        assertFalse(budget.canQueueInput())
        assertFalse(budget.canReleaseOutput())
    }

    @Test
    fun overflowRejectsWithoutLatestFrameReplacement() {
        val queue = DecoderAccessUnitQueue<TestAccessUnit>(2)
        val first = TestAccessUnit("A", 100)
        val second = TestAccessUnit("B", 200)
        val latest = TestAccessUnit("C", 300)
        queue.addLast(first)
        queue.addLast(second)

        assertFalse(queue.addLast(latest))
        assertEquals(1, queue.overflowCount)
        assertTrue(queue.firstOrNull() === first)
        assertEquals(2, queue.size)
    }
}
