package com.pctvmirror.tv

internal class SurfaceOwner<S : Any>(val viewId: Int) {
    var disposed = false
        internal set
    internal var candidate: SurfaceRegistration<S>? = null
}

internal class SurfaceRegistration<S : Any>(
    val owner: SurfaceOwner<S>,
    val generation: Long,
    val surface: S,
) {
    var width = 0
        internal set
    var height = 0
        internal set
    internal var destroyed = false
}

internal data class DecoderSurfaceTarget(val session: Long, val surfaceGeneration: Long)

internal class DecoderSurfaceBinding(val target: DecoderSurfaceTarget)

/** All calls are serialized by the decoder lock. Surfaces outlive individual TCP sessions. */
internal class ReceiverSurfaceLifecycle<S : Any> {
    private var latestViewId = -1
    private var nextGeneration = 0L
    private var nextSession = 0L
    private var failedCodecTarget: DecoderSurfaceTarget? = null
    private var retryAfterUs = 0L
    var intendedOwner: SurfaceOwner<S>? = null
        private set
    var active: SurfaceRegistration<S>? = null
        private set
    var session: Long? = null
        private set
    var codecBinding: DecoderSurfaceBinding? = null
        private set
    var staleCallbacks = 0L
        private set
    var duplicateCallbacks = 0L
        private set
    var ownerDisposals = 0L
        private set

    fun openOwner(viewId: Int): SurfaceOwner<S> {
        val owner = SurfaceOwner<S>(viewId)
        // Flutter allocates increasing IDs before sending the native creation request.
        if (viewId > latestViewId) {
            latestViewId = viewId
            intendedOwner = owner
        }
        return owner
    }

    fun created(owner: SurfaceOwner<S>, surface: S, valid: Boolean, width: Int, height: Int):
        SurfaceRegistration<S>? {
        if (owner.disposed || intendedOwner !== owner) {
            staleCallbacks++
            return null
        }
        val previous = owner.candidate?.takeIf { it.surface === surface }
        if (previous != null) {
            duplicateCallbacks++
            if (active === previous) return previous
        }
        val registration = previous ?:
            SurfaceRegistration(owner, ++nextGeneration, surface).also { owner.candidate = it }
        changed(registration, valid, width, height)
        return registration
    }

    fun changed(registration: SurfaceRegistration<S>?, valid: Boolean, width: Int, height: Int) {
        if (registration == null || registration.destroyed || registration.owner.disposed ||
            (active !== registration && (registration.owner !== intendedOwner ||
                registration.owner.candidate !== registration))
        ) {
            staleCallbacks++
            return
        }
        if (valid) {
            registration.width = width
            registration.height = height
            active = registration
        }
    }

    fun destroyed(registration: SurfaceRegistration<S>?) {
        if (registration == null || registration.destroyed) {
            duplicateCallbacks++
            return
        }
        registration.destroyed = true
        val owner = registration.owner
        if (owner.candidate === registration) owner.candidate = null
        if (active === registration) {
            active = null
        } else {
            staleCallbacks++
        }
    }

    fun dispose(owner: SurfaceOwner<S>) {
        if (owner.disposed) {
            duplicateCallbacks++
            return
        }
        owner.disposed = true
        ownerDisposals++
        if (intendedOwner === owner) intendedOwner = null
        if (active?.owner === owner) active = null
        owner.candidate = null
    }

    fun startSession(): Long = (++nextSession).also {
        session = it
        codecBinding = null
    }

    fun stopSession(expected: Long? = null): Boolean {
        if (expected != null && session != expected) return false
        session = null
        codecBinding = null
        return true
    }

    fun target(): DecoderSurfaceTarget? {
        val sessionId = session ?: return null
        val generation = active?.generation ?: return null
        return DecoderSurfaceTarget(sessionId, generation)
    }

    fun codecConfigured(target: DecoderSurfaceTarget): DecoderSurfaceBinding? {
        if (target != target()) return null
        clearConfigurationFailure()
        return DecoderSurfaceBinding(target).also { codecBinding = it }
    }

    fun canConfigure(target: DecoderSurfaceTarget, nowUs: Long): Boolean =
        target == target() && (failedCodecTarget != target || nowUs >= retryAfterUs)

    fun codecConfigurationFailed(target: DecoderSurfaceTarget, nowUs: Long) {
        if (target != target()) return
        retireCodec()
        failedCodecTarget = target
        retryAfterUs = nowUs + 250_000L
    }

    fun clearConfigurationFailure() {
        failedCodecTarget = null
        retryAfterUs = 0L
    }

    fun retireCodec() {
        codecBinding = null
    }

    fun acceptsCallback(binding: DecoderSurfaceBinding): Boolean =
        codecBinding === binding && binding.target == target()
}

/** A TextureView owns its Surface wrapper, but the framework owns its SurfaceTexture. */
internal class TextureSurfaceSlot<T : Any, S : Any>(private val release: (S) -> Unit) {
    private var texture: T? = null
    private var surface: S? = null

    fun current(source: T): S? = if (source === texture) surface else null

    fun replace(source: T, wrapper: S) {
        check(surface == null)
        texture = source
        surface = wrapper
    }

    fun clear(source: T? = null, beforeRelease: () -> Unit) {
        if (source != null && source !== texture) return
        val wrapper = surface ?: return
        texture = null
        surface = null
        try {
            beforeRelease()
        } finally {
            release(wrapper)
        }
    }
}

internal class SurfaceHandoffTiming(val startedUs: Long) {
    var replacementUs: Long? = null
        private set
    var configurationUs: Long? = null
        private set
    var configuredAtUs: Long? = null
        private set
    var keyframeAtUs: Long? = null
        private set
    var outputAtUs: Long? = null
        private set

    fun replaced(nowUs: Long) {
        replacementUs = nowUs - startedUs
    }

    fun configured(startUs: Long, endUs: Long) {
        configurationUs = endUs - startUs
        configuredAtUs = endUs
        keyframeAtUs = null
    }

    fun keyframe(nowUs: Long) {
        if (configuredAtUs != null && keyframeAtUs == null) keyframeAtUs = nowUs
    }

    fun output(nowUs: Long): Boolean {
        if (keyframeAtUs == null || outputAtUs != null) return false
        outputAtUs = nowUs
        return true
    }

    fun diagnostics(): Map<String, Double> = buildMap {
        replacementUs?.let { put("surfaceReplacementMs", it / 1_000.0) }
        configurationUs?.let { put("codecConfigurationMs", it / 1_000.0) }
        keyframeAtUs?.let { put("keyframeWaitMs", (it - checkNotNull(configuredAtUs)) / 1_000.0) }
        outputAtUs?.let { output ->
            put("firstOutputAfterKeyframeMs", (output - checkNotNull(keyframeAtUs)) / 1_000.0)
            put("totalRecoveryMs", (output - startedUs) / 1_000.0)
        }
    }
}
