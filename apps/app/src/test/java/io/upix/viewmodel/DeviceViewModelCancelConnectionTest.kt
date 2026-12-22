package io.upix.viewmodel

import io.upix.data.model.ConnectionState
import io.upix.data.repository.DeviceRepository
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
class DeviceViewModelCancelConnectionTest {
    @get:Rule
    val mainDispatcherRule = MainDispatcherRule()

    @Test
    fun cancelConnectionAbortsInFlightRequestAndTransitionsToDisconnected() =
        runTest(mainDispatcherRule.testDispatcher) {
            val appContext = RuntimeEnvironment.getApplication()
            val logRepository = LogRepository()
            val deviceRepository = DeviceRepository(logRepository)
            val pairingRepository = PairingRepository(appContext, logRepository)
            val coordinatorClient = CoordinatorClient(appContext, logRepository)
            val ioScheduler = TestCoroutineScheduler()
            val ioDispatcher = StandardTestDispatcher(ioScheduler)

            val viewModel = DeviceViewModel(
                deviceRepository = deviceRepository,
                pairingRepository = pairingRepository,
                coordinatorClient = coordinatorClient,
                logRepository = logRepository,
                stringProvider = StringProvider { resId, formatArgs ->
                    appContext.getString(resId, *formatArgs)
                },
                ioDispatcher = ioDispatcher
            )

            backgroundScope.launch { viewModel.uiState.collect {} }
            runCurrent()

            // Start a connection; with a separate IO scheduler it remains in CONNECTING.
            viewModel.requestConnection(
                host = "192.168.1.99",
                port = 9527,
                peerPubKeyB64 = "dGVzdC1wdWJrZXk="
            )
            runCurrent()
            assertEquals(ConnectionState.CONNECTING, viewModel.connectionState.value)

            // User taps Cancel on ConnectingCard.
            viewModel.cancelConnection()
            runCurrent()

            assertEquals(ConnectionState.DISCONNECTED, viewModel.connectionState.value)
            assertNull(viewModel.connectedEndpoint.value)
            assertNull(viewModel.uiState.value.connectionError)
            assertNull(viewModel.uiState.value.pendingFingerprintConfirm)

            // Drain IO scheduler: the canceled coroutine must not surface an error or flip state.
            ioScheduler.advanceUntilIdle()
            advanceUntilIdle()
            assertEquals(ConnectionState.DISCONNECTED, viewModel.connectionState.value)
            assertNull(viewModel.uiState.value.connectionError)
        }
}
