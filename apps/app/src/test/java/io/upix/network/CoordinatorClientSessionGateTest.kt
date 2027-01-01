package io.upix.network

import android.graphics.Bitmap
import android.net.Uri
import io.upix.data.model.ModelInfo
import io.upix.data.repository.EncoderSettings
import io.upix.data.repository.LogRepository
import io.upix.data.repository.ResolvedImageInput
import io.upix.nativelib.NCNNEngine
import java.io.File
import java.io.FileOutputStream
import java.util.Collections
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.GraphicsMode

@RunWith(RobolectricTestRunner::class)
class CoordinatorClientSessionGateTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private lateinit var sampleInput: ResolvedImageInput

    @Before
    fun setUp() {
        val file = tempFolder.newFile("sample.png")
        val bitmap = Bitmap.createBitmap(2, 2, Bitmap.Config.ARGB_8888)
        FileOutputStream(file).use { out ->
            assertTrue(bitmap.compress(Bitmap.CompressFormat.PNG, 100, out))
        }
        bitmap.recycle()
        sampleInput = ResolvedImageInput(
            uri = Uri.fromFile(file),
            displayName = "sample.png"
        )
    }

    @Test
    fun cancelRemoteTaskAndDisconnectReturnImmediatelyWhileSendIsBlocked() {
        val sendEntered = CountDownLatch(1)
        val sendRelease = CountDownLatch(1)
        val bridge = FakeNativeSessionBridge(
            nextHandle = 101L,
            onSend = { _, _ ->
                sendEntered.countDown()
                assertTrue("Timed out waiting to release send", sendRelease.await(5, TimeUnit.SECONDS))
                true
            }
        )
        val client = newConnectedClient(bridge)

        val resultRef = AtomicReference<Result<CoordinatorClient.RemoteTask>>()
        val uploadThread = Thread {
            resultRef.set(beginSampleTask(client))
        }.apply { start() }

        assertTrue("sendDistributedTask did not start in time", sendEntered.await(5, TimeUnit.SECONDS))

        val cancelMs = measureMillis { client.cancelRemoteTask() }
        assertTrue("cancelRemoteTask took ${cancelMs}ms while send was blocked", cancelMs < MAX_GATE_LATENCY_MS)
        assertEquals(listOf(101L), bridge.canceledHandles)

        val disconnectMs = measureMillis { client.disconnect() }
        assertTrue("disconnect took ${disconnectMs}ms while send was blocked", disconnectMs < MAX_GATE_LATENCY_MS)
        assertTrue(
            "closeDistributedSession must be deferred while send is in flight",
            bridge.closedHandles.isEmpty()
        )

        sendRelease.countDown()
        uploadThread.join(5_000)
        assertTrue("Upload thread did not finish", !uploadThread.isAlive)
        assertEquals(listOf(101L), bridge.closedHandles)
    }

    @Test
    fun cancelRemoteTaskAndDisconnectReturnImmediatelyWhileOpenSessionIsBlockedAndStaleHandleIsClosed() {
        val openEntered = CountDownLatch(1)
        val openRelease = CountDownLatch(1)
        val bridge = FakeNativeSessionBridge(
            nextHandle = 202L,
            onOpen = {
                openEntered.countDown()
                assertTrue("Timed out waiting to release open", openRelease.await(5, TimeUnit.SECONDS))
                202L
            }
        )
        val client = newConnectedClient(bridge)

        val resultRef = AtomicReference<Result<CoordinatorClient.RemoteTask>>()
        val uploadThread = Thread {
            resultRef.set(beginSampleTask(client))
        }.apply { start() }

        assertTrue("openDistributedSession did not start in time", openEntered.await(5, TimeUnit.SECONDS))

        val cancelMs = measureMillis { client.cancelRemoteTask() }
        assertTrue("cancelRemoteTask took ${cancelMs}ms while openSession was blocked", cancelMs < MAX_GATE_LATENCY_MS)

        val disconnectMs = measureMillis { client.disconnect() }
        assertTrue("disconnect took ${disconnectMs}ms while openSession was blocked", disconnectMs < MAX_GATE_LATENCY_MS)

        openRelease.countDown()
        uploadThread.join(5_000)
        assertTrue("Upload thread did not finish", !uploadThread.isAlive)

        assertTrue("Stale openSession must fail beginRemoteTask", resultRef.get().isFailure)
        assertEquals(0, bridge.sendCalls.get())
        assertEquals(listOf(202L), bridge.closedHandles)
    }

    @Test
    fun disconnectWhileBothSendAndReceiveInFlightClosesHandleOnceAfterBothComplete_sendFirst() {
        verifyDualLeaseDeferredClose(handle = 303L, releaseSendFirst = true)
    }

    @Test
    fun disconnectWhileBothSendAndReceiveInFlightClosesHandleOnceAfterBothComplete_receiveFirst() {
        verifyDualLeaseDeferredClose(handle = 404L, releaseSendFirst = false)
    }

    @Test
    fun resendSingleFrameDoesNotBlockCancelOrDisconnect() {
        val resendEntered = CountDownLatch(1)
        val resendRelease = CountDownLatch(1)
        val receiveCalls = AtomicInteger(0)
        val sendAttempt = AtomicInteger(0)
        val bridge = FakeNativeSessionBridge(
            nextHandle = 505L,
            onSend = { _, allowChunked ->
                if (sendAttempt.getAndIncrement() == 0) {
                    true
                } else {
                    assertTrue("resendSingleFrame must send with allowChunked=false", !allowChunked)
                    resendEntered.countDown()
                    assertTrue(
                        "Timed out waiting to release resendSingleFrame",
                        resendRelease.await(5, TimeUnit.SECONDS)
                    )
                    false
                }
            },
            onReceive = { _ ->
                if (receiveCalls.getAndIncrement() == 0) {
                    null
                } else {
                    byteArrayOf(1, 2, 3)
                }
            },
            lastErrorProvider = { "Distributed task failed: truncated" }
        )
        val client = newConnectedClient(bridge)

        val task = beginSampleTask(client).getOrThrow()
        task.sentChunked = true

        val awaitThread = Thread {
            task.awaitResult { _, _, _ -> }
        }.apply { start() }

        assertTrue("resendSingleFrame did not start in time", resendEntered.await(5, TimeUnit.SECONDS))

        val cancelMs = measureMillis { client.cancelRemoteTask() }
        assertTrue("cancelRemoteTask took ${cancelMs}ms during resendSingleFrame", cancelMs < MAX_GATE_LATENCY_MS)
        assertEquals(listOf(505L), bridge.canceledHandles)

        val disconnectMs = measureMillis { client.disconnect() }
        assertTrue("disconnect took ${disconnectMs}ms during resendSingleFrame", disconnectMs < MAX_GATE_LATENCY_MS)
        assertTrue(
            "closeDistributedSession must be deferred while resendSingleFrame is in flight",
            bridge.closedHandles.isEmpty()
        )

        resendRelease.countDown()
        awaitThread.join(5_000)
        assertTrue("Await thread did not finish", !awaitThread.isAlive)
        assertEquals(listOf(505L), bridge.closedHandles)
    }

    @Test
    fun beginRemoteTaskReopensSessionAndRetriesOnInitialSendFailure() {
        val openAttempt = AtomicInteger(0)
        val sendAttempts = Collections.synchronizedList(mutableListOf<Pair<Long, Boolean>>())
        val bridge = FakeNativeSessionBridge(
            nextHandle = 601L,
            onOpen = { if (openAttempt.getAndIncrement() == 0) 601L else 602L },
            onSend = { handle, allowChunked ->
                sendAttempts.add(handle to allowChunked)
                sendAttempts.size > 1
            }
        )
        val client = newConnectedClient(bridge)

        val result = beginSampleTask(client)

        assertTrue("Expected retry after reopen to succeed", result.isSuccess)
        assertEquals(listOf(601L to false, 602L to false), sendAttempts)
        assertEquals(listOf(601L), bridge.closedHandles)
        assertTrue("Client should stay connected after successful retry", client.isConnected())
    }

    @Test
    fun beginRemoteTaskFallsBackCleanlyOnUnsatisfiedLinkError() {
        val openAttempt = AtomicInteger(0)
        val bridge = FakeNativeSessionBridge(
            nextHandle = 701L,
            onOpen = { if (openAttempt.getAndIncrement() == 0) 701L else 702L },
            onSend = { _, _ -> throw UnsatisfiedLinkError("mock missing native bridge") }
        )
        val client = newConnectedClient(bridge)

        val result = beginSampleTask(client)

        assertTrue("Expected UnsatisfiedLinkError to be converted to Result.failure", result.isFailure)
        assertEquals(2, bridge.sendCalls.get())
        assertEquals(listOf(701L, 702L), bridge.closedHandles)
        assertFalse("Client should clear endpoint after retry exhaustion", client.isConnected())
    }

    @Test
    fun beginRemoteTaskAheadFailsWithoutOpeningSessionWhenNoHandleExists() {
        val openCalls = AtomicInteger(0)
        val bridge = FakeNativeSessionBridge(
            nextHandle = 801L,
            onOpen = {
                openCalls.incrementAndGet()
                801L
            }
        )
        val client = newConnectedClient(bridge)

        val result = client.beginRemoteTaskAhead(
            input = sampleInput,
            modelName = "test-model",
            tileSize = 0,
            tileOverlap = 8,
            outputFormat = "png"
        )

        assertTrue("beginRemoteTaskAhead must fail when no session handle is open", result.isFailure)
        assertEquals(0, openCalls.get())
        assertEquals(0, bridge.sendCalls.get())
        assertTrue("beginRemoteTaskAhead must not clear connected state", client.isConnected())
    }

    @Test
    fun modelTransfersFailWhenDisconnected() {
        val bridge = FakeNativeSessionBridge(nextHandle = 901L)
        val client = CoordinatorClient(
            context = RuntimeEnvironment.getApplication(),
            logRepository = LogRepository(),
            ensureIdentityReady = { true },
            sessionBridge = bridge
        )
        val model = ModelInfo(
            name = "test-model",
            scaleFactor = 2,
            totalSize = 1024L,
            paramPath = "/tmp/test.param",
            binPath = "/tmp/test.bin"
        )

        val uploadResult = client.uploadModelToPC(model)
        val downloadResult = client.downloadModelFromPC("test-model", "/tmp/out.param", "/tmp/out.bin")

        assertTrue("uploadModelToPC should fail when disconnected", uploadResult.isFailure)
        assertTrue(uploadResult.exceptionOrNull() is IllegalStateException)
        assertTrue("downloadModelFromPC should fail when disconnected", downloadResult.isFailure)
        assertTrue(downloadResult.exceptionOrNull() is IllegalStateException)
    }

    private fun verifyDualLeaseDeferredClose(handle: Long, releaseSendFirst: Boolean) {
        val receiveEntered = CountDownLatch(1)
        val receiveRelease = CountDownLatch(1)
        val sendAheadEntered = CountDownLatch(1)
        val sendAheadRelease = CountDownLatch(1)
        val sendCount = AtomicInteger(0)

        val bridge = FakeNativeSessionBridge(
            nextHandle = handle,
            onSend = { _, _ ->
                if (sendCount.getAndIncrement() == 0) {
                    true
                } else {
                    sendAheadEntered.countDown()
                    assertTrue(
                        "Timed out waiting to release ahead send",
                        sendAheadRelease.await(5, TimeUnit.SECONDS)
                    )
                    true
                }
            },
            onReceive = { _ ->
                receiveEntered.countDown()
                assertTrue(
                    "Timed out waiting to release receive",
                    receiveRelease.await(5, TimeUnit.SECONDS)
                )
                byteArrayOf(1, 2, 3, 4)
            }
        )
        val client = newConnectedClient(bridge)

        val firstTask = beginSampleTask(client).getOrThrow()

        val receiveThread = Thread {
            firstTask.awaitResult { _, _, _ -> }
        }.apply { start() }
        assertTrue("receive did not start in time", receiveEntered.await(5, TimeUnit.SECONDS))

        val sendAheadThread = Thread {
            client.beginRemoteTaskAhead(
                input = sampleInput,
                modelName = "test-model",
                tileSize = 0,
                tileOverlap = 8,
                outputFormat = "png"
            )
        }.apply { start() }
        assertTrue("beginRemoteTaskAhead send did not start in time", sendAheadEntered.await(5, TimeUnit.SECONDS))

        val disconnectMs = measureMillis { client.disconnect() }
        assertTrue("disconnect took ${disconnectMs}ms with active send+receive", disconnectMs < MAX_GATE_LATENCY_MS)
        assertTrue("Handle must not close while send and receive are active", bridge.closedHandles.isEmpty())

        if (releaseSendFirst) {
            sendAheadRelease.countDown()
            sendAheadThread.join(5_000)
            assertTrue("Send-ahead thread did not finish", !sendAheadThread.isAlive)
            assertTrue("Handle must not close until receive also completes", bridge.closedHandles.isEmpty())

            receiveRelease.countDown()
            receiveThread.join(5_000)
            assertTrue("Receive thread did not finish", !receiveThread.isAlive)
        } else {
            receiveRelease.countDown()
            receiveThread.join(5_000)
            assertTrue("Receive thread did not finish", !receiveThread.isAlive)
            assertTrue("Handle must not close until send also completes", bridge.closedHandles.isEmpty())

            sendAheadRelease.countDown()
            sendAheadThread.join(5_000)
            assertTrue("Send-ahead thread did not finish", !sendAheadThread.isAlive)
        }

        assertEquals(listOf(handle), bridge.closedHandles)
    }

    @Test
    @GraphicsMode(GraphicsMode.Mode.NATIVE)
    fun remoteTaskPersistValidatesBoundsAndReturnsEncodedBytesWithoutWritingStagingFile() {
        val bridge = FakeNativeSessionBridge(nextHandle = 701L)
        val client = newConnectedClient(bridge)
        val task = beginSampleTask(client).getOrThrow()

        val encodedOutput = java.io.ByteArrayOutputStream().use { out ->
            val bitmap = Bitmap.createBitmap(4, 6, Bitmap.Config.ARGB_8888)
            try {
                assertTrue(bitmap.compress(Bitmap.CompressFormat.PNG, 100, out))
            } finally {
                bitmap.recycle()
            }
            out.toByteArray()
        }
        val missingStagingDir = File(tempFolder.root, "nonexistent_remote_staging")
        val outputFile = File(missingStagingDir, "sample.png")

        val result = task.persist(encodedOutput, outputFile).getOrThrow()

        assertEquals(outputFile, result.outputFile)
        assertEquals(2, result.inputWidth)
        assertEquals(2, result.inputHeight)
        assertEquals(4, result.outputWidth)
        assertEquals(6, result.outputHeight)
        assertTrue("encodedBytes must be populated in memory", result.encodedBytes === encodedOutput)
        assertFalse("Staging parent directory must not be created", missingStagingDir.exists())
        assertFalse("Staging file must not be written to disk", outputFile.exists())
    }

    @Test
    @GraphicsMode(GraphicsMode.Mode.NATIVE)
    fun remoteTaskPersistRejectsUndecodableBytesWithoutCreatingStagingFile() {
        val bridge = FakeNativeSessionBridge(nextHandle = 702L)
        val client = newConnectedClient(bridge)
        val task = beginSampleTask(client).getOrThrow()

        val missingStagingDir = File(tempFolder.root, "invalid_remote_staging")
        val outputFile = File(missingStagingDir, "bad.png")

        val result = task.persist(byteArrayOf(0x00, 0x01, 0x02, 0x03), outputFile)

        assertTrue("Undecodable bytes must fail persist", result.isFailure)
        assertFalse("Staging parent directory must not be created", missingStagingDir.exists())
        assertFalse("Staging file must not be created", outputFile.exists())
    }

    private fun newConnectedClient(bridge: FakeNativeSessionBridge): CoordinatorClient {
        val context = RuntimeEnvironment.getApplication()
        val client = CoordinatorClient(
            context = context,
            logRepository = LogRepository(),
            ensureIdentityReady = { true },
            sessionBridge = bridge
        )
        assertEquals(
            "test-pubkey",
            client.requestConnection(host = "192.168.1.50", port = 9527, peerPubKeyB64 = "test-pubkey")
        )
        return client
    }

    private fun beginSampleTask(client: CoordinatorClient): Result<CoordinatorClient.RemoteTask> =
        client.beginRemoteTask(
            input = sampleInput,
            modelName = "test-model",
            tileSize = 0,
            tileOverlap = 8,
            outputFormat = "png"
        )

    private inline fun measureMillis(block: () -> Unit): Long {
        val startNanos = System.nanoTime()
        block()
        return TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - startNanos)
    }

    private class FakeNativeSessionBridge(
        private val nextHandle: Long,
        private val onOpen: () -> Long = { nextHandle },
        private val onSend: (handle: Long, allowChunked: Boolean) -> Boolean = { _, _ -> true },
        private val onReceive: (handle: Long) -> ByteArray? = { byteArrayOf(1) },
        private val lastErrorProvider: () -> String? = { "mock native error" }
    ) : NativeSessionBridge {
        val sendCalls = AtomicInteger(0)
        val canceledHandles: MutableList<Long> = Collections.synchronizedList(mutableListOf())
        val closedHandles: MutableList<Long> = Collections.synchronizedList(mutableListOf())

        override fun requestConnection(host: String, port: Int, peerPubKeyB64: String): String =
            peerPubKeyB64.ifEmpty { "learned-pubkey" }

        override fun openDistributedSession(host: String, port: Int, peerPubKeyB64: String): Long =
            onOpen()

        override fun sendDistributedTask(
            handle: Long,
            modelName: String,
            tileSize: Int,
            tileOverlap: Int,
            inputFormat: String,
            inputImage: ByteArray,
            outputFormat: String,
            outputQuality: Int,
            encoderSettings: EncoderSettings,
            outputScale: Double,
            outputWidth: Int,
            outputHeight: Int,
            resizeFilter: String,
            allowChunked: Boolean
        ): Boolean {
            sendCalls.incrementAndGet()
            return onSend(handle, allowChunked)
        }

        override fun receiveDistributedResult(
            handle: Long,
            progressListener: NCNNEngine.DistributedProgressListener
        ): ByteArray? = onReceive(handle)

        override fun cancelDistributedTask(handle: Long): Boolean {
            canceledHandles.add(handle)
            return true
        }

        override fun closeDistributedSession(handle: Long) {
            closedHandles.add(handle)
        }

        override fun getLastError(): String? = lastErrorProvider()

        override fun refreshPeerCapabilities() {
            // No-op in JVM unit tests so NCNNEngine native library is not loaded.
        }
    }

    private companion object {
        private const val MAX_GATE_LATENCY_MS = 50L
    }
}
