package io.upix.viewmodel

import io.upix.R
import io.upix.data.model.ConnectionState
import io.upix.data.model.RemoteEndpoint
import io.upix.data.repository.DeviceRepository
import io.upix.data.repository.LastPairedPC
import io.upix.data.repository.LogRepository
import io.upix.data.repository.PairingRepository
import io.upix.network.CoordinatorClient
import io.upix.util.StringProvider
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.TestCoroutineScheduler
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@OptIn(ExperimentalCoroutinesApi::class)
@RunWith(RobolectricTestRunner::class)
class DeviceViewModelAutoReconnectTest {
    @get:Rule
    val mainDispatcherRule = MainDispatcherRule()

    private val pairedPc = LastPairedPC(
        host = "192.168.1.42",
        port = 9527,
        identityPubKey = "dGVzdC1wdWJrZXk=",
        fingerprint = "0123456789ABCDEF"
    )

    @Test
    fun offlineAutoReconnectRunsOnceAndStaysSilentWithoutErrorBanner() =
        runTest(mainDispatcherRule.testDispatcher) {
            val appContext = RuntimeEnvironment.getApplication()
            val logRepository = LogRepository()
            val deviceRepository = DeviceRepository(logRepository)
            val pairingRepository = PairingRepository(appContext, logRepository)
            val coordinatorClient = CoordinatorClient(appContext, logRepository)
            var connectAttempts = 0

            val viewModel = DeviceViewModel(
                deviceRepository = deviceRepository,
                pairingRepository = pairingRepository,
                coordinatorClient = coordinatorClient,
                logRepository = logRepository,
                stringProvider = StringProvider { resId, formatArgs ->
                    appContext.getString(resId, *formatArgs)
                },
                ioDispatcher = mainDispatcherRule.testDispatcher,
                autoReconnectOnInit = true,
                lastPairedPcProvider = { pairedPc },
                connectHandler = { _, _, _ ->
                    connectAttempts += 1
                    null
                }
            )

            backgroundScope.launch { viewModel.uiState.collect {} }
            advanceUntilIdle()

            assertEquals(1, connectAttempts)
            assertEquals(ConnectionState.DISCONNECTED, viewModel.connectionState.value)
            assertNull(viewModel.uiState.value.connectionError)

            // Repeated calls in the same ViewModel session must be a no-op.
            viewModel.tryAutoReconnect()
            advanceUntilIdle()

            assertEquals(1, connectAttempts)
            assertEquals(ConnectionState.DISCONNECTED, viewModel.connectionState.value)
            assertNull(viewModel.uiState.value.connectionError)
        }

    @Test
    fun tryAutoReconnectSkipsWhenAlreadyConnected() =
        runTest(mainDispatcherRule.testDispatcher) {
            val appContext = RuntimeEnvironment.getApplication()
            val logRepository = LogRepository()
            val deviceRepository = DeviceRepository(logRepository)
            val endpoint = RemoteEndpoint("192.168.1.42", 9527, "0123456789ABCDEF")
            deviceRepository.setConnected(endpoint)
            val pairingRepository = PairingRepository(appContext, logRepository)
            val coordinatorClient = CoordinatorClient(appContext, logRepository)
            var connectAttempts = 0

            val viewModel = DeviceViewModel(
                deviceRepository = deviceRepository,
                pairingRepository = pairingRepository,
                coordinatorClient = coordinatorClient,
                logRepository = logRepository,
                stringProvider = StringProvider { resId, formatArgs ->
                    appContext.getString(resId, *formatArgs)
                },
                ioDispatcher = mainDispatcherRule.testDispatcher,
                autoReconnectOnInit = true,
                lastPairedPcProvider = { pairedPc },
                connectHandler = { _, _, _ ->
                    connectAttempts += 1
                    null
                }
            )

            backgroundScope.launch { viewModel.uiState.collect {} }
            advanceUntilIdle()

            assertEquals(0, connectAttempts)
            assertEquals(ConnectionState.CONNECTED, viewModel.connectionState.value)
            assertEquals(endpoint, viewModel.connectedEndpoint.value)
            assertNull(viewModel.uiState.value.connectionError)
        }

    @Test
    fun tryAutoReconnectSkipsWhenAlreadyConnectingAndDoesNotCancelInFlightJob() =
        runTest(mainDispatcherRule.testDispatcher) {
            val appContext = RuntimeEnvironment.getApplication()
            val logRepository = LogRepository()
            val deviceRepository = DeviceRepository(logRepository)
            val pairingRepository = PairingRepository(appContext, logRepository)
            val coordinatorClient = CoordinatorClient(appContext, logRepository)
            val ioScheduler = TestCoroutineScheduler()
            val ioDispatcher = StandardTestDispatcher(ioScheduler)
            var lastPairedReads = 0

            val viewModel = DeviceViewModel(
                deviceRepository = deviceRepository,
                pairingRepository = pairingRepository,
                coordinatorClient = coordinatorClient,
                logRepository = logRepository,
                stringProvider = StringProvider { resId, formatArgs ->
                    appContext.getString(resId, *formatArgs)
                },
                ioDispatcher = ioDispatcher,
                autoReconnectOnInit = false,
                lastPairedPcProvider = {
                    lastPairedReads += 1
                    pairedPc
                },
                connectHandler = { _, _, _ -> null }
            )

            backgroundScope.launch { viewModel.uiState.collect {} }
            runCurrent()

            // Explicit connect starts and remains CONNECTING while ioScheduler is paused.
            viewModel.requestConnection("192.168.1.99", 9527, "dGVzdC1wdWJrZXk=")
            runCurrent()
            assertEquals(ConnectionState.CONNECTING, viewModel.connectionState.value)

            // Calling tryAutoReconnect must skip without cancelling the in-flight request.
            viewModel.tryAutoReconnect()
            runCurrent()
            assertEquals(0, lastPairedReads)
            assertEquals(ConnectionState.CONNECTING, viewModel.connectionState.value)

            // When the explicit connect finishes with failure, its error banner is still shown.
            ioScheduler.advanceUntilIdle()
            advanceUntilIdle()
            assertEquals(ConnectionState.DISCONNECTED, viewModel.connectionState.value)
            assertEquals(
                appContext.getString(R.string.connection_error_connect_failed),
                viewModel.uiState.value.connectionError
            )
        }

    @Test
    fun tryAutoReconnectSkipsAfterUserDisconnect() =
        runTest(mainDispatcherRule.testDispatcher) {
            val appContext = RuntimeEnvironment.getApplication()
            val logRepository = LogRepository()
            val deviceRepository = DeviceRepository(logRepository)
            val pairingRepository = PairingRepository(appContext, logRepository)
            val coordinatorClient = CoordinatorClient(appContext, logRepository)
            var connectAttempts = 0

            val viewModel = DeviceViewModel(
                deviceRepository = deviceRepository,
                pairingRepository = pairingRepository,
                coordinatorClient = coordinatorClient,
                logRepository = logRepository,
                stringProvider = StringProvider { resId, formatArgs ->
                    appContext.getString(resId, *formatArgs)
                },
                ioDispatcher = mainDispatcherRule.testDispatcher,
                autoReconnectOnInit = false,
                lastPairedPcProvider = { pairedPc },
                connectHandler = { _, _, _ ->
                    connectAttempts += 1
                    null
                }
            )

            backgroundScope.launch { viewModel.uiState.collect {} }
            viewModel.disconnect()
            viewModel.tryAutoReconnect()
            advanceUntilIdle()

            assertEquals(0, connectAttempts)
            assertEquals(ConnectionState.DISCONNECTED, viewModel.connectionState.value)
            assertNull(viewModel.uiState.value.connectionError)
        }
}
