package com.pctvmirror.tv

import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertNotSame
import kotlin.test.assertNull
import kotlin.test.assertSame
import kotlin.test.assertTrue

class ReceiverSurfaceLifecycleTest {
    private val lifecycle = ReceiverSurfaceLifecycle<Any>()

    private fun create(viewId: Int): SurfaceRegistration<Any> = create(lifecycle.openOwner(viewId))

    private fun create(owner: SurfaceOwner<Any>, surface: Any = Any()): SurfaceRegistration<Any> =
        checkNotNull(lifecycle.created(owner, surface, true, 640, 360))

    @Test fun createReplacementBeforeDestroyingOldSurface() {
        val a = create(1)
        lifecycle.startSession()
        val oldCodec = checkNotNull(lifecycle.codecConfigured(checkNotNull(lifecycle.target())))
        val b = create(2)
        val newCodec = checkNotNull(lifecycle.codecConfigured(checkNotNull(lifecycle.target())))
        lifecycle.destroyed(a)

        assertSame(b, lifecycle.active)
        assertFalse(lifecycle.acceptsCallback(oldCodec))
        assertTrue(lifecycle.acceptsCallback(newCodec))
    }

    @Test fun createReplacementAfterDestroyingOldSurface() {
        val a = create(1)
        lifecycle.destroyed(a)
        assertNull(lifecycle.active)
        assertSame(create(2), lifecycle.active)
    }

    @Test fun staleSizeChangeDoesNotOverwriteActiveDimensions() {
        val a = create(1)
        val b = create(2)
        lifecycle.changed(a, true, 10, 20)
        assertEquals(640, b.width)
        assertEquals(360, b.height)
        assertEquals(1L, lifecycle.staleCallbacks)
    }

    @Test fun duplicateCreateAndDestroyAreIdempotent() {
        val a = create(1)
        assertSame(a, create(a.owner, a.surface))
        lifecycle.destroyed(a)
        lifecycle.destroyed(a)
        assertNull(lifecycle.active)
        assertEquals(2L, lifecycle.duplicateCallbacks)
    }

    @Test fun invalidReplacementKeepsOldSurfaceAndCanBecomeValid() {
        val a = create(1)
        val owner = lifecycle.openOwner(2)
        val pending = checkNotNull(lifecycle.created(owner, Any(), false, 1920, 1080))
        assertSame(a, lifecycle.active)
        lifecycle.changed(pending, true, 1920, 1080)
        assertSame(pending, lifecycle.active)
    }

    @Test fun obsoleteOwnerCannotReclaimTargetEvenAfterNewOwnerDisposes() {
        val a = create(1)
        val b = lifecycle.openOwner(3)
        val outOfOrder = lifecycle.openOwner(2)
        assertNull(lifecycle.created(outOfOrder, Any(), true, 1, 1))
        lifecycle.dispose(b)
        assertNull(lifecycle.created(a.owner, Any(), true, 1, 1))
        assertSame(a, lifecycle.active)
    }

    @Test fun rapidHandoffsIgnoreEventsFromBothOldOwners() {
        val a = create(1)
        val b = create(2)
        val c = create(3)
        lifecycle.destroyed(b)
        lifecycle.changed(a, true, 9, 9)
        lifecycle.destroyed(a)
        assertSame(c, lifecycle.active)
        assertTrue(a.generation < b.generation && b.generation < c.generation)
    }

    @Test fun destructionWithoutReplacementInvalidatesCodecTarget() {
        val a = create(1)
        lifecycle.startSession()
        val codec = checkNotNull(lifecycle.codecConfigured(checkNotNull(lifecycle.target())))
        lifecycle.destroyed(a)
        assertNull(lifecycle.active)
        assertNull(lifecycle.target())
        assertFalse(lifecycle.acceptsCallback(codec))
    }

    @Test fun disposalWithoutDestroyRetiresRegistrationAndPreventsLateCreate() {
        val a = create(1)
        lifecycle.dispose(a.owner)
        assertNull(lifecycle.active)
        assertNull(lifecycle.created(a.owner, Any(), true, 1, 1))
        assertEquals(1L, lifecycle.ownerDisposals)
    }

    @Test fun disposalAfterDestroyAndDuplicateDisposalAreSafe() {
        val a = create(1)
        lifecycle.destroyed(a)
        lifecycle.dispose(a.owner)
        lifecycle.dispose(a.owner)
        assertNull(lifecycle.active)
        assertEquals(1L, lifecycle.ownerDisposals)
    }

    @Test fun disposingOldOwnerDoesNotClearReplacement() {
        val a = create(1)
        val b = create(2)
        lifecycle.dispose(a.owner)
        lifecycle.destroyed(a)
        assertSame(b, lifecycle.active)
    }

    @Test fun textureWrappersAreReleasedOnceAndOnlyAfterRetiringTheirRegistration() {
        val events = mutableListOf<String>()
        val slot = TextureSurfaceSlot<Any, String> { events.add("released $it") }
        val oldTexture = Any()
        val newTexture = Any()
        slot.replace(oldTexture, "A")
        assertEquals("A", slot.current(oldTexture))
        slot.clear(oldTexture) { events.add("retired A") }
        slot.replace(newTexture, "B")
        slot.clear(oldTexture) { error("A stale callback must not clear B") }
        assertEquals("B", slot.current(newTexture))
        slot.clear { events.add("retired B") }
        slot.clear(newTexture) { error("B was already cleared") }
        assertEquals(listOf("retired A", "released A", "retired B", "released B"), events)
    }

    @Test fun failedConfigurationLeavesSameTargetEligibleForRecovery() {
        create(1)
        lifecycle.startSession()
        val target = checkNotNull(lifecycle.target())
        assertTrue(lifecycle.canConfigure(target, 1_000))
        lifecycle.codecConfigurationFailed(target, 1_000)
        assertNull(lifecycle.codecBinding)
        assertEquals(target, lifecycle.target())
        assertFalse(lifecycle.canConfigure(target, 250_999))
        assertTrue(lifecycle.canConfigure(target, 251_000))
        val replacement = checkNotNull(lifecycle.codecConfigured(target))
        assertTrue(lifecycle.acceptsCallback(replacement))
    }

    @Test fun lateCallbackFromRetiredCodecFailsEvenWhenSurfaceGenerationIsUnchanged() {
        create(1)
        lifecycle.startSession()
        val target = checkNotNull(lifecycle.target())
        val oldCodec = checkNotNull(lifecycle.codecConfigured(target))
        lifecycle.retireCodec()
        val replacement = checkNotNull(lifecycle.codecConfigured(target))
        assertNotSame(oldCodec, replacement)
        assertFalse(lifecycle.acceptsCallback(oldCodec))
        assertTrue(lifecycle.acceptsCallback(replacement))
    }

    @Test fun sessionStopAndReconnectKeepSurfaceOwnershipAndRejectOldCodec() {
        val a = create(1)
        val oldSession = lifecycle.startSession()
        val oldCodec = checkNotNull(lifecycle.codecConfigured(checkNotNull(lifecycle.target())))
        val pending = lifecycle.openOwner(2)
        assertTrue(lifecycle.stopSession(oldSession))
        assertNull(lifecycle.target())
        val b = create(pending)
        val newSession = lifecycle.startSession()
        lifecycle.destroyed(a)
        assertFalse(lifecycle.stopSession(oldSession))
        assertNull(lifecycle.codecConfigured(oldCodec.target))
        assertSame(b, lifecycle.active)
        assertEquals(DecoderSurfaceTarget(newSession, b.generation), lifecycle.target())
    }

    @Test fun recoveryFinishesOnlyAfterDecodedOutputAndMeasuresEachStage() {
        val timing = SurfaceHandoffTiming(100_000)
        timing.replaced(112_000)
        timing.configured(113_000, 135_000)
        assertFalse(timing.output(150_000))
        timing.keyframe(176_000)
        assertFalse("totalRecoveryMs" in timing.diagnostics())
        assertTrue(timing.output(184_000))
        assertFalse(timing.output(210_000))
        assertEquals(
            mapOf("surfaceReplacementMs" to 12.0, "codecConfigurationMs" to 22.0,
                "keyframeWaitMs" to 41.0, "firstOutputAfterKeyframeMs" to 8.0, "totalRecoveryMs" to 84.0),
            timing.diagnostics(),
        )
    }
}
