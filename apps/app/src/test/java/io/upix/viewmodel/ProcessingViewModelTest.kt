package io.upix.viewmodel

import android.net.Uri
import io.upix.GpuIdleReleaseScheduler
import io.upix.data.model.LocalItemPhase
import io.upix.data.model.ModelImportResult
import io.upix.data.model.ModelInfo
import io.upix.data.model.ProcessingStatus
import io.upix.data.model.ProcessingTask
import io.upix.data.model.RemoteItemPhase
import io.upix.service.DevicePowerSource
import io.upix.service.DevicePowerTier
import io.upix.service.ForegroundProgressSnapshot
import io.upix.service.ProcessingForegroundCoordinator
import io.upix.data.repository.BatchOutputDirectory
import io.upix.data.repository.BatchOutputStore
import io.upix.data.repository.ImageProcessingSession
import io.upix.data.repository.ImageProcessingStore
import io.upix.data.repository.InputSourceResolver
import io.upix.data.repository.LogRepository
import io.upix.data.repository.ModelProvider
import io.upix.data.repository.NativeProcessResult
import io.upix.data.repository.PersistedQueueItem
import io.upix.data.repository.PersistedQueueItemStatus
import io.upix.data.repository.ProcessingCheckpoint
import io.upix.data.repository.ProcessingCheckpointDelta
import io.upix.data.repository.ProcessingCheckpointRepository
import io.upix.data.repository.ProcessingCheckpointStore
import io.upix.data.repository.ProcessingFailureDetail
import io.upix.data.repository.ProcessingPendingItem
import io.upix.data.repository.ProcessingQueueRepository
import io.upix.data.repository.ProcessingQueueSnapshot
import io.upix.data.repository.ProcessingQueueStore
import io.upix.data.repository.QualityEnhancementSettings
import io.upix.data.repository.ResolvedImageInput
import io.upix.util.StringProvider
import java.io.File
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.currentTime
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@OptIn(ExperimentalCoroutinesApi::class)
@RunWith(RobolectricTestRunner::class)
class ProcessingViewModelTest {
    @get:Rule
    val mainDispatcherRule = MainDispatcherRule()

    @Test
    fun retryFailedOnlyKeepsDeferredPendingAndTransitionsToIdle() = runTest(mainDispatcherRule.testDispatcher) {
        val failedUri = "content://images/failed.jpg"
        val deferredUri = "content://images/deferred.jpg"
        val initialCheckpoint = ProcessingCheckpoint(
            taskId = "task-1",
            source = "content://source/tree",
            modelName = "Real-ESRGANv3-anime-x2",
            distributedMode = false,
            totalItems = 3,
            completedItems = 1,
            outputDirectory = "/tmp/out",
            outputDirectoryUri = null,
            createdAtEpochMs = 1L,
            updatedAtEpochMs = 1L,
            pendingItems = listOf(
                ProcessingPendingItem(uri = failedUri, displayName = "failed.jpg", attempts = 1),
                ProcessingPendingItem(uri = deferredUri, displayName = "deferred.jpg", attempts = 0)
            ),
            failureDetails = listOf(
                ProcessingFailureDetail(
                    uri = failedUri,
                    displayName = "failed.jpg",
                    errorMessage = "previous failure",
                    attempts = 1
                )
            )
        )
        val checkpointStore = FakeCheckpointStore(initialCheckpoint)
        val inputSourceResolver = FakeInputSourceResolver()
        val imageProcessingStore = FakeImageProcessingStore()

        val viewModel = makeViewModel(
            inputSourceRepository = inputSourceResolver,
            checkpointRepository = checkpointStore,
            nativeImageProcessingRepository = imageProcessingStore
        )

        advanceUntilIdle()

        viewModel.retryFailedItems()
        advanceUntilIdle()

        val state = viewModel.uiState.value
        val task = state.task
        assertNotNull(task)
        assertEquals(ProcessingStatus.IDLE, task?.status)
        assertEquals(2, task?.completedItems)
        assertEquals(1, task?.pendingItems)
        assertEquals(0, task?.failedItems)
        assertFalse(state.isProcessing)
        assertFalse(state.canRetryFailedOnly)
        assertEquals(1, state.checkpointSummary?.pendingItems)
        assertEquals(0, state.checkpointSummary?.failedItems)
        assertEquals(1, state.checkpointSummary?.deferredItems)

        assertEquals(listOf(failedUri), imageProcessingStore.processedUris)
        assertEquals(0, inputSourceResolver.resolveCallCount)

        val updatedCheckpoint = checkpointStore.loadCheckpoint()
        assertNotNull(updatedCheckpoint)
        assertEquals(
            listOf(deferredUri),
            updatedCheckpoint?.pendingItems?.map { item -> item.uri }
        )
        assertTrue(updatedCheckpoint?.failureDetails?.isEmpty() == true)
        assertNull(updatedCheckpoint?.queueItemId)
        assertTrue(checkpointStore.persistedCheckpoints.all { it.queueItemId == null })
    }

    @Test
    fun discardCheckpointClearsResumeCapability() = runTest(mainDispatcherRule.testDispatcher) {
        val checkpointStore = FakeCheckpointStore(
            ProcessingCheckpoint(
                taskId = "task-2",
                source = "content://source/tree",
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false,
                totalItems = 2,
                completedItems = 1,
                outputDirectory = "/tmp/out",
                outputDirectoryUri = null,
                createdAtEpochMs = 1L,
                updatedAtEpochMs = 1L,
                pendingItems = listOf(
                    ProcessingPendingItem(
                        uri = "content://images/pending.jpg",
                        displayName = "pending.jpg",
                        attempts = 0
                    )
                )
            )
        )

        val viewModel = makeViewModel(
            checkpointRepository = checkpointStore
        )

        advanceUntilIdle()
        assertNotNull(viewModel.uiState.value.checkpointSummary)

        viewModel.discardCheckpoint()
        advanceUntilIdle()

        val state = viewModel.uiState.value
        assertFalse(state.canRetryFailedOnly)
        assertNull(state.checkpointSummary)
        assertEquals(1, checkpointStore.clearCallCount)
        assertNull(checkpointStore.loadCheckpoint())
    }

    @Test
    fun resumePendingItemOnlyProcessesSelectedPendingUri() = runTest(mainDispatcherRule.testDispatcher) {
        val firstUri = "content://images/first.jpg"
        val secondUri = "content://images/second.jpg"
        val checkpointStore = FakeCheckpointStore(
            ProcessingCheckpoint(
                taskId = "task-3",
                source = "content://source/tree",
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false,
                totalItems = 2,
                completedItems = 0,
                outputDirectory = "/tmp/out",
                outputDirectoryUri = null,
                createdAtEpochMs = 1L,
                updatedAtEpochMs = 1L,
                pendingItems = listOf(
                    ProcessingPendingItem(uri = firstUri, displayName = "first.jpg", attempts = 0),
                    ProcessingPendingItem(uri = secondUri, displayName = "second.jpg", attempts = 0)
                )
            )
        )
        val imageProcessingStore = FakeImageProcessingStore()
        val viewModel = makeViewModel(
            checkpointRepository = checkpointStore,
            nativeImageProcessingRepository = imageProcessingStore
        )

        advanceUntilIdle()
        viewModel.resumePendingItem(firstUri)
        advanceUntilIdle()

        val state = viewModel.uiState.value
        assertEquals(ProcessingStatus.IDLE, state.task?.status)
        assertEquals(1, state.task?.completedItems)
        assertEquals(1, state.task?.pendingItems)
        assertEquals(0, state.task?.failedItems)
        assertEquals(listOf(firstUri), imageProcessingStore.processedUris)
        val updatedCheckpoint = checkpointStore.loadCheckpoint()
        assertNotNull(updatedCheckpoint)
        assertEquals(listOf(secondUri), updatedCheckpoint?.pendingItems?.map { item -> item.uri })
        assertTrue(updatedCheckpoint?.failureDetails?.isEmpty() == true)
    }

    @Test
    fun retryFailedItemOnlyRetriesSelectedFailedUri() = runTest(mainDispatcherRule.testDispatcher) {
        val firstFailedUri = "content://images/failed-1.jpg"
        val secondFailedUri = "content://images/failed-2.jpg"
        val deferredUri = "content://images/deferred.jpg"
        val checkpointStore = FakeCheckpointStore(
            ProcessingCheckpoint(
                taskId = "task-4",
                source = "content://source/tree",
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false,
                totalItems = 4,
                completedItems = 1,
                outputDirectory = "/tmp/out",
                outputDirectoryUri = null,
                createdAtEpochMs = 1L,
                updatedAtEpochMs = 1L,
                pendingItems = listOf(
                    ProcessingPendingItem(uri = firstFailedUri, displayName = "failed-1.jpg", attempts = 1),
                    ProcessingPendingItem(uri = secondFailedUri, displayName = "failed-2.jpg", attempts = 2),
                    ProcessingPendingItem(uri = deferredUri, displayName = "deferred.jpg", attempts = 0)
                ),
                failureDetails = listOf(
                    ProcessingFailureDetail(
                        uri = firstFailedUri,
                        displayName = "failed-1.jpg",
                        errorMessage = "error-1",
                        attempts = 1
                    ),
                    ProcessingFailureDetail(
                        uri = secondFailedUri,
                        displayName = "failed-2.jpg",
                        errorMessage = "error-2",
                        attempts = 2
                    )
                )
            )
        )
        val imageProcessingStore = FakeImageProcessingStore()
        val viewModel = makeViewModel(
            checkpointRepository = checkpointStore,
            nativeImageProcessingRepository = imageProcessingStore
        )

        advanceUntilIdle()
        viewModel.retryFailedItem(firstFailedUri)
        advanceUntilIdle()

        val state = viewModel.uiState.value
        assertEquals(ProcessingStatus.PARTIAL_FAILURE, state.task?.status)
        assertEquals(2, state.task?.completedItems)
        assertEquals(2, state.task?.pendingItems)
        assertEquals(1, state.task?.failedItems)
        assertEquals(listOf(firstFailedUri), imageProcessingStore.processedUris)
        val updatedCheckpoint = checkpointStore.loadCheckpoint()
        assertNotNull(updatedCheckpoint)
        assertEquals(
            listOf(secondFailedUri, deferredUri),
            updatedCheckpoint?.pendingItems?.map { item -> item.uri }
        )
        assertEquals(
            listOf(secondFailedUri),
            updatedCheckpoint?.failureDetails?.map { detail -> detail.uri }
        )
    }

    @Test
    fun enqueueBatchDeduplicatesPendingBatchWithSameConfiguration() = runTest(mainDispatcherRule.testDispatcher) {
        val source = "content://source/dedup"
        val inputUri = "content://images/dedup.jpg"
        val inputSourceResolver = FakeInputSourceResolver().apply {
            register(source, listOf(inputUri))
        }

        val viewModel = makeViewModel(
            inputSourceRepository = inputSourceResolver
        )

        advanceUntilIdle()
        val firstBatchId = viewModel.enqueueBatch(
            imagePath = source,
            modelName = "Real-ESRGANv3-anime-x2",
            distributedMode = false,
            outputDirectoryUri = null
        )
        val secondBatchId = viewModel.enqueueBatch(
            imagePath = source,
            modelName = "Real-ESRGANv3-anime-x2",
            distributedMode = false,
            outputDirectoryUri = null
        )
        advanceUntilIdle()

        assertNotNull(firstBatchId)
        assertEquals(firstBatchId, secondBatchId)

        val queueItems = viewModel.uiState.value.queueItems
        assertEquals(1, queueItems.size)
        assertEquals(firstBatchId, queueItems.first().id)
        assertEquals(PersistedQueueItemStatus.PENDING, queueItems.first().status)
        assertEquals(1, queueItems.first().expectedItems)
    }

    @Test
    fun batchQueueProcessesPendingBatchesSequentially() = runTest(mainDispatcherRule.testDispatcher) {
        val sourceA = "content://source/a"
        val sourceB = "content://source/b"
        val uriA = "content://images/a.jpg"
        val uriB = "content://images/b.jpg"
        val inputSourceResolver = FakeInputSourceResolver().apply {
            register(sourceA, listOf(uriA))
            register(sourceB, listOf(uriB))
        }
        val imageProcessingStore = FakeImageProcessingStore()
        val viewModel = makeViewModel(
            inputSourceRepository = inputSourceResolver,
            nativeImageProcessingRepository = imageProcessingStore
        )

        advanceUntilIdle()
        viewModel.enqueueBatch(
            imagePath = sourceA,
            modelName = "Real-ESRGANv3-anime-x2",
            distributedMode = false,
            outputDirectoryUri = null
        )
        viewModel.enqueueBatch(
            imagePath = sourceB,
            modelName = "Real-ESRGANv3-anime-x2",
            distributedMode = false,
            outputDirectoryUri = null
        )
        advanceUntilIdle()

        viewModel.startBatchQueue()
        advanceUntilIdle()

        assertEquals(listOf(uriA, uriB), imageProcessingStore.processedUris)
        val finalState = viewModel.uiState.value
        assertEquals(2, finalState.queueItems.size)
        assertEquals(
            listOf(PersistedQueueItemStatus.COMPLETED, PersistedQueueItemStatus.COMPLETED),
            finalState.queueItems.map { item -> item.status }
        )
        assertFalse(finalState.isQueueRunning)
        assertEquals(ProcessingStatus.COMPLETED, finalState.task?.status)
    }

    @Test
    fun singleAndQueuedLocalRunsPropagateTtaAndDoubleUpscaleFlagsToSession() =
        runTest(mainDispatcherRule.testDispatcher) {
            val singleSource = "content://source/single-quality"
            val singleUri = "content://images/single-quality.jpg"
            val batchSource = "content://source/batch-quality"
            val batchUri = "content://images/batch-quality.jpg"
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register(singleSource, listOf(singleUri))
                register(batchSource, listOf(batchUri))
            }
            val imageProcessingStore = FakeImageProcessingStore()
            val viewModel = makeViewModel(
                inputSourceRepository = inputSourceResolver,
                nativeImageProcessingRepository = imageProcessingStore
            )

            advanceUntilIdle()

            // Default single run: both flags off
            viewModel.startProcessing(
                imagePath = singleSource,
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false
            )
            advanceUntilIdle()
            assertEquals(
                listOf(Pair(false, false)),
                imageProcessingStore.openedQualityFlags
            )

            // Explicit single run flags override store settings
            viewModel.startProcessing(
                imagePath = singleSource,
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false,
                ttaMode = true,
                doubleUpscale = true
            )
            advanceUntilIdle()
            assertEquals(
                listOf(Pair(false, false), Pair(true, true)),
                imageProcessingStore.openedQualityFlags
            )

            // Queued batch local run reads current QualityEnhancementSettings from store
            imageProcessingStore.updateQualityEnhancementSettings(
                QualityEnhancementSettings(ttaMode = true, doubleUpscale = false)
            )
            viewModel.enqueueBatch(
                imagePath = batchSource,
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false,
                outputDirectoryUri = null
            )
            advanceUntilIdle()
            viewModel.startBatchQueue()
            advanceUntilIdle()

            assertEquals(
                listOf(Pair(false, false), Pair(true, true), Pair(true, false)),
                imageProcessingStore.openedQualityFlags
            )
            assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
        }

    @Test
    fun multiSourceBatchRunsAsSingleQueueRowAndProcessesAllImages() = runTest(mainDispatcherRule.testDispatcher) {
        // 相册多选合并批次：InputSourceSpec.encode 产出的 upix://multi: 源
        // 一次入队（一行队列/一份 checkpoint），run 把成员图全部跑完。
        val uriA = "content://media/external/images/media/31"
        val uriB = "content://media/external/images/media/42"
        val mergedSource = io.upix.data.repository.InputSourceSpec.encode(listOf(uriA, uriB))
        assertNotNull(mergedSource)
        val inputSourceResolver = FakeInputSourceResolver().apply {
            register(mergedSource!!, listOf(uriA, uriB))
        }
        val imageProcessingStore = FakeImageProcessingStore()
        val viewModel = makeViewModel(
            inputSourceRepository = inputSourceResolver,
            nativeImageProcessingRepository = imageProcessingStore
        )

        advanceUntilIdle()
        val batchId = viewModel.enqueueBatch(
            imagePath = mergedSource!!,
            modelName = "Real-ESRGANv3-anime-x2",
            distributedMode = false,
            outputDirectoryUri = null
        )
        advanceUntilIdle()

        assertNotNull(batchId)
        val queueItems = viewModel.uiState.value.queueItems
        assertEquals(1, queueItems.size)
        assertEquals(mergedSource, queueItems.first().source)
        assertEquals(2, queueItems.first().expectedItems)

        viewModel.startBatchQueue()
        advanceUntilIdle()

        assertEquals(listOf(uriA, uriB), imageProcessingStore.processedUris)
        val finalState = viewModel.uiState.value
        assertEquals(1, finalState.queueItems.size)
        assertEquals(PersistedQueueItemStatus.COMPLETED, finalState.queueItems.first().status)
        assertEquals(ProcessingStatus.COMPLETED, finalState.task?.status)
        assertEquals(2, finalState.task?.totalItems)
        assertFalse(finalState.isQueueRunning)
    }

    @Test
    fun batchQueueStopsOnFailureAndAllowsRetry() = runTest(mainDispatcherRule.testDispatcher) {
        val sourceA = "content://source/fail-first"
        val sourceB = "content://source/second"
        val failedUri = "content://images/fail.jpg"
        val secondUri = "content://images/ok.jpg"
        val inputSourceResolver = FakeInputSourceResolver().apply {
            register(sourceA, listOf(failedUri))
            register(sourceB, listOf(secondUri))
        }
        val imageProcessingStore = FakeImageProcessingStore().apply {
            failingUris += failedUri
        }
        val viewModel = makeViewModel(
            inputSourceRepository = inputSourceResolver,
            nativeImageProcessingRepository = imageProcessingStore
        )

        advanceUntilIdle()
        viewModel.enqueueBatch(
            imagePath = sourceA,
            modelName = "Real-ESRGANv3-anime-x2",
            distributedMode = false,
            outputDirectoryUri = null
        )
        viewModel.enqueueBatch(
            imagePath = sourceB,
            modelName = "Real-ESRGANv3-anime-x2",
            distributedMode = false,
            outputDirectoryUri = null
        )
        advanceUntilIdle()

        viewModel.startBatchQueue()
        advanceUntilIdle()

        val stateAfterFailure = viewModel.uiState.value
        assertFalse(stateAfterFailure.isQueueRunning)
        // 失败的批次不再被移除：保留为 FAILED 行，供 QueueSheet 重试。
        assertEquals(2, stateAfterFailure.queueItems.size)
        val failedItem = stateAfterFailure.queueItems.first { item -> item.source == sourceA }
        assertEquals(PersistedQueueItemStatus.FAILED, failedItem.status)
        assertNotNull(failedItem.lastErrorMessage)
        val pendingItem = stateAfterFailure.queueItems.first { item -> item.source == sourceB }
        assertEquals(PersistedQueueItemStatus.PENDING, pendingItem.status)
        assertEquals(ProcessingStatus.FAILED, stateAfterFailure.task?.status)

        imageProcessingStore.failingUris.clear()
        viewModel.startBatchQueue()
        advanceUntilIdle()

        // 重启队列只跑 PENDING 批次（B）；FAILED 的 A 需要显式 retry。
        assertEquals(
            listOf(failedUri, secondUri),
            imageProcessingStore.processedUris
        )
        val stateAfterRetry = viewModel.uiState.value
        assertEquals(2, stateAfterRetry.queueItems.size)
        assertEquals(
            PersistedQueueItemStatus.FAILED,
            stateAfterRetry.queueItems.first { item -> item.source == sourceA }.status
        )
        assertEquals(
            PersistedQueueItemStatus.COMPLETED,
            stateAfterRetry.queueItems.first { item -> item.source == sourceB }.status
        )
        assertFalse(stateAfterRetry.isQueueRunning)
        assertEquals(ProcessingStatus.COMPLETED, stateAfterRetry.task?.status)
    }

    @Test
    fun cancelQueuedRunKeepsRowAsFailedWithMessage() = runTest(mainDispatcherRule.testDispatcher) {
        val source = "content://source/cancel"
        val uri = "content://images/cancel.jpg"
        val inputSourceResolver = FakeInputSourceResolver().apply {
            register(source, listOf(uri))
        }
        val processLatch = java.util.concurrent.CountDownLatch(1)
        val imageProcessingStore = FakeImageProcessingStore().apply {
            processBlocker = { processLatch.await() }
        }
        // 处理放到真实 Default 线程并阻塞在闩上，制造可取消的运行中状态。
        val viewModel = makeViewModel(
            inputSourceRepository = inputSourceResolver,
            nativeImageProcessingRepository = imageProcessingStore,
            defaultDispatcher = Dispatchers.Default
        )

        advanceUntilIdle()
        viewModel.enqueueBatch(
            imagePath = source,
            modelName = "Real-ESRGANv3-anime-x2",
            distributedMode = false,
            outputDirectoryUri = null
        )
        advanceUntilIdle()
        viewModel.startBatchQueue()
        advanceUntilIdle()
        assertEquals(PersistedQueueItemStatus.RUNNING, viewModel.uiState.value.queueItems.first().status)
        assertTrue(viewModel.uiState.value.isProcessing)

        // 等处理真正开始（Default 线程阻塞在闩上），再取消并放行。
        // 启动链路也会在 openSession(Dispatchers.Default) 后切回测试调度器，
        // 需在轮询期间持续 pump advanceUntilIdle()，避免恢复续体被饿死。
        waitForTrue(pump = { advanceUntilIdle() }) { imageProcessingStore.processingEntered }
        viewModel.cancelProcessing()
        processLatch.countDown()
        // 收尾链路在真实 Default 线程与测试调度器之间往返，advanceUntilIdle 单发
        // 会与异步恢复竞争：轮询直到行离开 RUNNING 再断言。
        waitForTrue(pump = { advanceUntilIdle() }) {
            viewModel.uiState.value.queueItems.first().status !=
                PersistedQueueItemStatus.RUNNING && !viewModel.uiState.value.isProcessing
        }

        val state = viewModel.uiState.value
        // 取消的批次保留为 FAILED 行（不再被移除），队列停止。
        assertEquals(1, state.queueItems.size)
        assertEquals(PersistedQueueItemStatus.FAILED, state.queueItems.first().status)
        assertNotNull(state.queueItems.first().lastErrorMessage)
        assertFalse(state.isQueueRunning)
        assertEquals(ProcessingStatus.CANCELED, state.task?.status)
        assertFalse(state.isProcessing)
    }

    @Test
    fun cancelProcessingSignalsLocalSessionCancelsDecodeAheadPreservesCheckpointAndIgnoresStaleProgress() =
        runTest(mainDispatcherRule.testDispatcher) {
            val source = "content://source/local-cancel-bridge"
            val firstUri = "content://images/first.jpg"
            val secondUri = "content://images/second.jpg"
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register(source, listOf(firstUri, secondUri))
            }
            val checkpointStore = FakeCheckpointStore(null)
            val cancelObservedLatch = java.util.concurrent.CountDownLatch(1)
            val staleProgressSentLatch = java.util.concurrent.CountDownLatch(1)
            val prefetchStartedLatch = java.util.concurrent.CountDownLatch(1)

            val imageProcessingStore = FakeImageProcessingStore().apply {
                onSessionCancel = { cancelObservedLatch.countDown() }
                onPrefetch = {
                    prefetchStartedLatch.countDown()
                    cancelObservedLatch.await(2, java.util.concurrent.TimeUnit.SECONDS)
                }
                processBlocker = {
                    // Wait until cancelProcessing() signals session.cancel().
                    cancelObservedLatch.await(5, java.util.concurrent.TimeUnit.SECONDS)
                }
                progressEventsByUri[firstUri] = listOf(
                    Triple(0, 75, 14),
                    Triple(1, 100, 0)
                )
                onAfterProgressEvent = { staleProgressSentLatch.countDown() }
            }

            val viewModel = makeViewModel(
                inputSourceRepository = inputSourceResolver,
                checkpointRepository = checkpointStore,
                nativeImageProcessingRepository = imageProcessingStore,
                defaultDispatcher = Dispatchers.Default,
                ioDispatcher = Dispatchers.IO
            )

            advanceUntilIdle()
            viewModel.startProcessing(
                imagePath = source,
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false,
                outputDirectoryUri = null
            )
            waitForTrue(pump = { advanceUntilIdle() }) { imageProcessingStore.processingEntered }
            prefetchStartedLatch.await(2, java.util.concurrent.TimeUnit.SECONDS)

            viewModel.cancelProcessing()
            assertTrue(
                "cancelProcessing() must invoke ImageProcessingSession.cancel()",
                cancelObservedLatch.await(2, java.util.concurrent.TimeUnit.SECONDS)
            )
            assertEquals(1, imageProcessingStore.cancelCalls.get())

            // Wait for stale progress events emitted after CANCELED to be ignored,
            // and for the run's finally block to close the session and clear processingJob.
            staleProgressSentLatch.await(2, java.util.concurrent.TimeUnit.SECONDS)
            waitForTrue(pump = { advanceUntilIdle() }) {
                imageProcessingStore.closeCalls.get() == 1 && !viewModel.isProcessingJobActive()
            }

            val state = viewModel.uiState.value
            val task = state.task
            assertNotNull(task)
            assertEquals(ProcessingStatus.CANCELED, task?.status)
            assertFalse(state.isProcessing)
            assertNull("Stale progress must not overwrite localPhase", task?.localPhase)
            assertNull("Stale progress must not overwrite localItemProgress", task?.localItemProgress)
            assertNull("Stale progress must not overwrite localItemEtaSeconds", task?.localItemEtaSeconds)
            assertEquals("Stale progress must not overwrite progress", 0.0f, task?.progress ?: 0.0f, 0.0001f)

            val savedCheckpoint = checkpointStore.loadCheckpoint()
            assertNotNull("Checkpoint must be preserved after cancellation", savedCheckpoint)
            assertEquals(2, savedCheckpoint?.pendingItems?.size)
            assertEquals(1, imageProcessingStore.closeCalls.get())
            assertFalse("New runs must be unblocked once canceled run finishes", viewModel.isProcessingJobActive())
        }

    @Test
    fun cancelDuringLoadingModelCancelsAndClosesOpenedSessionWithoutStartingInference() =
        runTest(mainDispatcherRule.testDispatcher) {
            val source = "content://source/cancel-during-loading"
            val firstUri = "content://images/only.jpg"
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register(source, listOf(firstUri))
            }
            val checkpointStore = FakeCheckpointStore(null)
            val openEntered = java.util.concurrent.atomic.AtomicBoolean(false)
            val releaseOpenLatch = java.util.concurrent.CountDownLatch(1)

            val imageProcessingStore = FakeImageProcessingStore().apply {
                onOpenSession = {
                    openEntered.set(true)
                    releaseOpenLatch.await(5, java.util.concurrent.TimeUnit.SECONDS)
                }
            }

            val viewModel = makeViewModel(
                inputSourceRepository = inputSourceResolver,
                checkpointRepository = checkpointStore,
                nativeImageProcessingRepository = imageProcessingStore,
                defaultDispatcher = Dispatchers.Default
            )

            advanceUntilIdle()
            viewModel.startProcessing(
                imagePath = source,
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false,
                outputDirectoryUri = null
            )
            waitForTrue(pump = { advanceUntilIdle() }) { openEntered.get() }

            viewModel.cancelProcessing()
            releaseOpenLatch.countDown()

            waitForTrue(pump = { advanceUntilIdle() }) {
                imageProcessingStore.closeCalls.get() == 1 && !viewModel.isProcessingJobActive()
            }

            assertEquals(1, imageProcessingStore.cancelCalls.get())
            assertEquals(1, imageProcessingStore.closeCalls.get())
            assertTrue("Inference must not start when canceled during LOADING_MODEL", imageProcessingStore.processedUris.isEmpty())
            assertEquals(ProcessingStatus.CANCELED, viewModel.uiState.value.task?.status)
            assertNotNull(checkpointStore.loadCheckpoint())
        }

    @Test
    fun cancelProcessingHoldsCancelingUntilTeardownIgnoresProgressEmitsForegroundCompletionAndAllowsImmediateRestart() =
        runTest(mainDispatcherRule.testDispatcher) {
            val source = "content://source/canceling-lifecycle"
            val firstUri = "content://images/first.jpg"
            val secondUri = "content://images/second.jpg"
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register(source, listOf(firstUri, secondUri))
            }
            val checkpointStore = FakeCheckpointStore(null)
            val coordinator = ProcessingForegroundCoordinator(org.robolectric.RuntimeEnvironment.getApplication())
            val completions = mutableListOf<io.upix.service.ForegroundCompletionSnapshot>()
            val completionJob = launch(kotlinx.coroutines.test.UnconfinedTestDispatcher(testScheduler)) {
                coordinator.completions.collect { completions += it }
            }

            val releaseProcessLatch = java.util.concurrent.CountDownLatch(1)
            val closeEntered = java.util.concurrent.atomic.AtomicBoolean(false)
            val releaseCloseLatch = java.util.concurrent.CountDownLatch(1)
            val staleProgressSentLatch = java.util.concurrent.CountDownLatch(1)
            val blockFirstRun = java.util.concurrent.atomic.AtomicBoolean(true)

            val imageProcessingStore = FakeImageProcessingStore().apply {
                processBlocker = {
                    if (blockFirstRun.get()) {
                        releaseProcessLatch.await(5, java.util.concurrent.TimeUnit.SECONDS)
                    }
                }
                progressEventsByUri[firstUri] = listOf(
                    Triple(0, 80, 12),
                    Triple(1, 100, 0)
                )
                onAfterProgressEvent = {
                    if (blockFirstRun.get()) {
                        staleProgressSentLatch.countDown()
                    }
                }
                onCloseSession = {
                    if (blockFirstRun.get()) {
                        closeEntered.set(true)
                        releaseCloseLatch.await(5, java.util.concurrent.TimeUnit.SECONDS)
                    }
                }
            }

            val viewModel = makeViewModel(
                inputSourceRepository = inputSourceResolver,
                checkpointRepository = checkpointStore,
                nativeImageProcessingRepository = imageProcessingStore,
                foregroundCoordinator = coordinator,
                defaultDispatcher = Dispatchers.Default,
                ioDispatcher = Dispatchers.IO
            )

            try {
                advanceUntilIdle()
                viewModel.startProcessing(
                    imagePath = source,
                    modelName = "Real-ESRGANv3-anime-x2",
                    distributedMode = false,
                    outputDirectoryUri = null
                )
                waitForTrue(pump = { advanceUntilIdle() }) { imageProcessingStore.processingEntered }

                // Cancel while active native processing is in flight: must enter CANCELING and stay isProcessing=true.
                viewModel.cancelProcessing()
                advanceUntilIdle()

                val cancelingState = viewModel.uiState.value
                assertEquals(ProcessingStatus.CANCELING, cancelingState.task?.status)
                assertTrue(cancelingState.isProcessing)
                assertTrue(cancelingState.isCanceling)
                assertNull(cancelingState.task?.progress)
                assertNull(cancelingState.task?.localPhase)
                assertNull(cancelingState.task?.localItemProgress)
                assertNull(cancelingState.task?.localItemEtaSeconds)
                assertTrue(coordinator.state.value.active)
                assertTrue(coordinator.state.value.isCanceling)
                assertNull(coordinator.state.value.overallProgressPercent)
                assertTrue("Completion must not fire before teardown finishes", completions.isEmpty())

                // Release inference so stale progress callbacks fire while CANCELING, then hold in close().
                releaseProcessLatch.countDown()
                assertTrue(staleProgressSentLatch.await(2, java.util.concurrent.TimeUnit.SECONDS))
                waitForTrue(pump = { advanceUntilIdle() }) { closeEntered.get() }
                advanceUntilIdle()

                val duringCloseState = viewModel.uiState.value
                assertEquals(ProcessingStatus.CANCELING, duringCloseState.task?.status)
                assertTrue(duringCloseState.isProcessing)
                assertNull("Stale progress during CANCELING must be dropped", duringCloseState.task?.progress)
                assertNull("Stale localPhase during CANCELING must be dropped", duringCloseState.task?.localPhase)
                assertNull("Stale localItemProgress during CANCELING must be dropped", duringCloseState.task?.localItemProgress)
                assertNull("Stale localItemEtaSeconds during CANCELING must be dropped", duringCloseState.task?.localItemEtaSeconds)

                // Release close(): teardown finishes -> transitions CANCELING -> CANCELED and emits completion.
                releaseCloseLatch.countDown()
                waitForTrue(pump = { advanceUntilIdle() }) {
                    !viewModel.uiState.value.isProcessing && !viewModel.isProcessingJobActive()
                }

                val canceledState = viewModel.uiState.value
                assertEquals(ProcessingStatus.CANCELED, canceledState.task?.status)
                assertFalse(canceledState.isProcessing)
                assertFalse(canceledState.isCanceling)
                assertNull(canceledState.task?.currentItemName)
                assertFalse(coordinator.state.value.active)
                assertFalse(coordinator.state.value.isCanceling)
                assertEquals(1, completions.size)
                assertTrue(completions.single().canceled)
                assertFalse(completions.single().completed)

                // First tap after teardown finishes must immediately start a new run and complete cleanly.
                blockFirstRun.set(false)
                viewModel.startProcessing(
                    imagePath = source,
                    modelName = "Real-ESRGANv3-anime-x2",
                    distributedMode = false,
                    outputDirectoryUri = null
                )
                waitForTrue(pump = { advanceUntilIdle() }) {
                    viewModel.uiState.value.task?.status == ProcessingStatus.COMPLETED &&
                        !viewModel.uiState.value.isProcessing
                }
                assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
                assertEquals(2, completions.size)
                assertTrue(completions.last().completed)
            } finally {
                releaseProcessLatch.countDown()
                releaseCloseLatch.countDown()
                completionJob.cancel()
            }
        }

    @Test
    fun cancelProcessingWithNoActiveJobTransitionsDirectlyToCanceled() =
        runTest(mainDispatcherRule.testDispatcher) {
            val viewModel = makeViewModel()
            advanceUntilIdle()

            viewModel.cancelProcessing()
            advanceUntilIdle()

            assertFalse(viewModel.uiState.value.isProcessing)
            assertFalse(viewModel.uiState.value.isCanceling)
        }

    @Test
    fun failedOnlyQueueRetryUsesCheckpointFailedUrisOnly() = runTest(mainDispatcherRule.testDispatcher) {
        val source = "content://source/queue-failed-only"
        val failedUri = "content://images/failed.jpg"
        val deferredUri = "content://images/deferred.jpg"
        val checkpointStore = FakeCheckpointStore(
            ProcessingCheckpoint(
                taskId = "checkpoint-failed-only",
                source = source,
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false,
                totalItems = 3,
                completedItems = 1,
                outputDirectory = "/tmp/out",
                outputDirectoryUri = null,
                createdAtEpochMs = 1L,
                updatedAtEpochMs = 1L,
                pendingItems = listOf(
                    ProcessingPendingItem(uri = failedUri, displayName = "failed.jpg", attempts = 2),
                    ProcessingPendingItem(uri = deferredUri, displayName = "deferred.jpg", attempts = 0)
                ),
                failureDetails = listOf(
                    ProcessingFailureDetail(
                        uri = failedUri,
                        displayName = "failed.jpg",
                        errorMessage = "previous failure",
                        attempts = 2
                    )
                )
            )
        )
        val inputSourceResolver = FakeInputSourceResolver().apply {
            register(source, listOf("content://images/ignored.jpg"))
        }
        val imageProcessingStore = FakeImageProcessingStore()
        val viewModel = makeViewModel(
            inputSourceRepository = inputSourceResolver,
            checkpointRepository = checkpointStore,
            nativeImageProcessingRepository = imageProcessingStore
        )

        advanceUntilIdle()
        viewModel.enqueueBatch(
            imagePath = source,
            modelName = "Real-ESRGANv3-anime-x2",
            distributedMode = false,
            outputDirectoryUri = null
        )
        advanceUntilIdle()

        val queueItemId = viewModel.uiState.value.queueItems.first().id
        viewModel.retryQueuedBatchFailedOnly(queueItemId)
        advanceUntilIdle()

        val configuredItem = viewModel.uiState.value.queueItems.first()
        assertTrue(configuredItem.retryFailedOnly)
        assertEquals(PersistedQueueItemStatus.PENDING, configuredItem.status)
        inputSourceResolver.resetCallCount()

        viewModel.startBatchQueue()
        advanceUntilIdle()

        // 失败项重试成功后任务进入 IDLE：批次行回到 PENDING 并被队列链式推进，
        // 剩余的延迟项随后也跑完（批次最终 COMPLETED，不静默滞留工作）。
        assertEquals(listOf(failedUri, deferredUri), imageProcessingStore.processedUris)
        assertEquals(0, inputSourceResolver.resolveCallCount)

        val finalState = viewModel.uiState.value
        assertEquals(1, finalState.queueItems.size)
        assertEquals(PersistedQueueItemStatus.COMPLETED, finalState.queueItems.first().status)
        assertEquals(ProcessingStatus.COMPLETED, finalState.task?.status)
        assertFalse(finalState.isQueueRunning)

        val updatedCheckpoint = checkpointStore.loadCheckpoint()
        assertNull(updatedCheckpoint)
    }

    @Test
    fun queuedBatchUsesMatchingCheckpointForResume() = runTest(mainDispatcherRule.testDispatcher) {
        val source = "content://source/queue-resume"
        val pendingUriA = "content://images/pending-a.jpg"
        val pendingUriB = "content://images/pending-b.jpg"
        val checkpointStore = FakeCheckpointStore(
            ProcessingCheckpoint(
                taskId = "checkpoint-queue-resume",
                source = source,
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false,
                totalItems = 3,
                completedItems = 1,
                outputDirectory = "/tmp/out",
                outputDirectoryUri = null,
                createdAtEpochMs = 1L,
                updatedAtEpochMs = 1L,
                pendingItems = listOf(
                    ProcessingPendingItem(uri = pendingUriA, displayName = "pending-a.jpg", attempts = 0),
                    ProcessingPendingItem(uri = pendingUriB, displayName = "pending-b.jpg", attempts = 0)
                )
            )
        )
        val inputSourceResolver = FakeInputSourceResolver().apply {
            register(source, listOf("content://images/ignored.jpg"))
        }
        val imageProcessingStore = FakeImageProcessingStore()

        val viewModel = makeViewModel(
            inputSourceRepository = inputSourceResolver,
            checkpointRepository = checkpointStore,
            nativeImageProcessingRepository = imageProcessingStore
        )

        advanceUntilIdle()
        viewModel.enqueueBatch(
            imagePath = source,
            modelName = "Real-ESRGANv3-anime-x2",
            distributedMode = false,
            outputDirectoryUri = null
        )
        val queueItemId = viewModel.uiState.value.queueItems.single().id
        checkpointStore.persistCheckpoint(
            requireNotNull(checkpointStore.loadCheckpoint()).copy(queueItemId = queueItemId)
        )
        advanceUntilIdle()
        inputSourceResolver.resetCallCount()

        viewModel.startBatchQueue()
        advanceUntilIdle()

        assertEquals(listOf(pendingUriA, pendingUriB), imageProcessingStore.processedUris)
        assertEquals(0, inputSourceResolver.resolveCallCount)
        val finalState = viewModel.uiState.value
        assertEquals(1, finalState.queueItems.size)
        assertEquals(PersistedQueueItemStatus.COMPLETED, finalState.queueItems.first().status)
        assertEquals(ProcessingStatus.COMPLETED, finalState.task?.status)
        assertTrue(checkpointStore.persistedCheckpoints.isNotEmpty())
        assertTrue(checkpointStore.persistedCheckpoints.all { it.queueItemId == queueItemId })
        assertTrue(checkpointStore.persistedCheckpoints.all { it.taskId != it.queueItemId })
    }
    @Test
    fun manualResumeCompletesOriginalQueueRowAndStoresOutputUri() = runTest(mainDispatcherRule.testDispatcher) {
        val source = "content://source/manual-queued-resume"
        val imageUri = "content://images/manual-resume.jpg"
        val queueItemId = "original-queue-row"
        val checkpointStore = FakeCheckpointStore(
            ProcessingCheckpoint(
                taskId = "independent-task-id",
                source = source,
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false,
                totalItems = 1,
                completedItems = 0,
                outputDirectory = "/tmp/out",
                createdAtEpochMs = 1L,
                updatedAtEpochMs = 1L,
                pendingItems = listOf(ProcessingPendingItem(imageUri, "manual-resume.jpg")),
                queueItemId = queueItemId
            )
        )
        val queueStore = FakeQueueStore(
            ProcessingQueueSnapshot(
                items = listOf(
                    PersistedQueueItem(
                        id = queueItemId,
                        source = source,
                        modelName = "Real-ESRGANv3-anime-x2",
                        distributedMode = false,
                        createdAtEpochMs = 1L,
                        status = PersistedQueueItemStatus.FAILED
                    )
                )
            )
        )
        val resolver = FakeInputSourceResolver().apply { register(source, listOf(imageUri)) }
        val viewModel = makeViewModel(
            inputSourceRepository = resolver,
            checkpointRepository = checkpointStore,
            queueRepository = queueStore
        )

        advanceUntilIdle()
        viewModel.resumeLastProcessing()
        advanceUntilIdle()

        val completedItem = viewModel.uiState.value.queueItems.single()
        assertEquals(queueItemId, completedItem.id)
        assertEquals(PersistedQueueItemStatus.COMPLETED, completedItem.status)
        assertEquals("content://outputs/manual-resume.jpg", completedItem.lastOutputUri)
        assertTrue(checkpointStore.persistedCheckpoints.all { it.queueItemId == queueItemId })
        assertTrue(checkpointStore.persistedCheckpoints.all { it.taskId != it.queueItemId })
    }


    @Test
    fun queueStatePersistsAcrossViewModelRecreation() = runTest(mainDispatcherRule.testDispatcher) {
        val source = "content://source/persist"
        val uri = "content://images/persist.jpg"
        val inputSourceResolver = FakeInputSourceResolver().apply {
            register(source, listOf(uri))
        }
        val initialQueueStore = FakeQueueStore()
        val modelProvider = FakeModelProvider(testModel())

        val firstViewModel = makeViewModel(
            modelRepository = modelProvider,
            inputSourceRepository = inputSourceResolver,
            queueRepository = initialQueueStore
        )

        advanceUntilIdle()
        firstViewModel.enqueueBatch(
            imagePath = source,
            modelName = "Real-ESRGANv3-anime-x2",
            distributedMode = false,
            outputDirectoryUri = null
        )
        advanceUntilIdle()

        val persistedSnapshot = initialQueueStore.loadQueue()
        assertEquals(1, persistedSnapshot.items.size)
        assertFalse(persistedSnapshot.isQueueRunning)
        assertEquals(PersistedQueueItemStatus.PENDING, persistedSnapshot.items.first().status)

        val restoredQueueStore = FakeQueueStore(initialSnapshot = persistedSnapshot)
        val restoredViewModel = makeViewModel(
            modelRepository = modelProvider,
            inputSourceRepository = inputSourceResolver,
            queueRepository = restoredQueueStore
        )

        advanceUntilIdle()
        val restoredState = restoredViewModel.uiState.value
        assertEquals(1, restoredState.queueItems.size)
        assertEquals(source, restoredState.queueItems.first().source)
        assertEquals(1, restoredState.queueItems.first().expectedItems)
        assertFalse(restoredState.isQueueRunning)
    }

    @Test
    fun queueStatePersistsAcrossViewModelRecreationWithDiskRepository() = runTest(mainDispatcherRule.testDispatcher) {
        val source = "content://source/disk"
        val uri = "content://images/disk.jpg"
        val context = RuntimeEnvironment.getApplication()
        val queueFile = File(context.filesDir, "processing_queue.json")
        queueFile.delete()

        val inputSourceResolver = FakeInputSourceResolver().apply {
            register(source, listOf(uri))
        }
        val modelProvider = FakeModelProvider(testModel())
        val queueStore = ProcessingQueueRepository(context, LogRepository())
        val firstViewModel = makeViewModel(
            modelRepository = modelProvider,
            inputSourceRepository = inputSourceResolver,
            queueRepository = queueStore
        )

        advanceUntilIdle()
        firstViewModel.enqueueBatch(
            imagePath = source,
            modelName = "Real-ESRGANv3-anime-x2",
            distributedMode = false,
            outputDirectoryUri = null
        )
        advanceUntilIdle()
        // persistQueue writes on Dispatchers.IO, which advanceUntilIdle does not
        // cover — poll the real filesystem until the estimate lands. The first
        // write persists expectedItems=null; a second write follows once
        // estimateQueuedBatchExpectedItems resolves the source.
        waitForTrue(pump = { advanceUntilIdle() }) {
            queueFile.exists() &&
                queueStore.loadQueue().items.firstOrNull()?.expectedItems == 1
        }

        val restoredQueueStore = ProcessingQueueRepository(context, LogRepository())
        val restoredViewModel = makeViewModel(
            modelRepository = modelProvider,
            inputSourceRepository = inputSourceResolver,
            queueRepository = restoredQueueStore
        )

        advanceUntilIdle()
        val restoredState = restoredViewModel.uiState.value
        assertEquals(1, restoredState.queueItems.size)
        assertEquals(source, restoredState.queueItems.first().source)
        assertEquals(1, restoredState.queueItems.first().expectedItems)
        assertFalse(restoredState.isQueueRunning)
        assertEquals(PersistedQueueItemStatus.PENDING, restoredQueueStore.loadQueue().items.first().status)

        queueFile.delete()
    }

    @Test
    fun completedQueuedBatchPopulatesLastRunOutcomeAndDismissPreservesQueue() =
        runTest(mainDispatcherRule.testDispatcher) {
            val source = "content://source/outcome-complete"
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register(source, listOf("content://images/a.png", "content://images/b.png"))
            }
            val imageProcessingStore = FakeImageProcessingStore()
            val viewModel = makeViewModel(
                inputSourceRepository = inputSourceResolver,
                nativeImageProcessingRepository = imageProcessingStore
            )

            advanceUntilIdle()
            val batchId = viewModel.enqueueBatch(
                imagePath = source,
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false,
                outputDirectoryUri = null
            )
            assertNotNull(batchId)
            viewModel.startBatchQueue()
            advanceUntilIdle()

            val state = viewModel.uiState.value
            val outcome = state.lastRunOutcome
            assertNotNull(outcome)
            assertEquals(batchId, outcome?.batchId)
            assertEquals(ProcessingStatus.COMPLETED, outcome?.status)
            assertEquals("Real-ESRGANv3-anime-x2", outcome?.modelName)
            assertEquals(2, outcome?.completedItems)
            assertEquals(2, outcome?.totalItems)
            assertEquals(0, outcome?.failedItems)
            assertEquals("content://outputs/a.png", outcome?.outputUri)
            assertEquals("content://images/a.png", outcome?.inputUri)
            assertNull(outcome?.lastErrorMessage)
            assertEquals("content://outputs/a.png", viewModel.outputUriForQueuedBatch(batchId!!))
            assertEquals(
                PairedPreviewUris(
                    outputUri = "content://outputs/a.png",
                    inputUri = "content://images/a.png"
                ),
                viewModel.previewPairForQueuedBatch(batchId)
            )
            assertEquals("content://images/a.png", state.queueItems.first().lastInputUri)

            viewModel.dismissLastRunOutcome()
            assertNull(viewModel.uiState.value.lastRunOutcome)
            assertEquals(1, viewModel.uiState.value.queueItems.size)
            assertEquals(PersistedQueueItemStatus.COMPLETED, viewModel.uiState.value.queueItems.first().status)
        }

    @Test
    fun overwriteOriginalWithoutBackupOmitsCompareInputUri() =
        runTest(mainDispatcherRule.testDispatcher) {
            val source = "content://source/overwrite-no-backup"
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register(source, listOf("content://images/solo.png"))
            }
            val imageProcessingStore = FakeImageProcessingStore()
            val viewModel = makeViewModel(
                inputSourceRepository = inputSourceResolver,
                nativeImageProcessingRepository = imageProcessingStore
            )

            advanceUntilIdle()
            val batchId = viewModel.enqueueBatch(
                imagePath = source,
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false,
                outputDirectoryUri = null,
                overwriteOriginal = true,
                backupOriginal = false
            )
            assertNotNull(batchId)
            viewModel.startBatchQueue()
            advanceUntilIdle()

            val outcome = viewModel.uiState.value.lastRunOutcome
            assertNotNull(outcome)
            assertEquals(ProcessingStatus.COMPLETED, outcome?.status)
            assertEquals("content://outputs/solo.png", outcome?.outputUri)
            assertNull(outcome?.inputUri)
            val pair = viewModel.previewPairForQueuedBatch(batchId!!)
            assertEquals("content://outputs/solo.png", pair?.outputUri)
            assertNull(pair?.inputUri)
        }

    @Test
    fun completedMultiItemBatchPopulatesFullCompareMapOnOutcomeAndQueueItem() =
        runTest(mainDispatcherRule.testDispatcher) {
            val source = "content://source/multi-compare"
            val inputUris = listOf(
                "content://images/p1.png",
                "content://images/p2.png",
                "content://images/p3.png",
                "content://images/p4.png"
            )
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register(source, inputUris)
            }
            val imageProcessingStore = FakeImageProcessingStore()
            val viewModel = makeViewModel(
                inputSourceRepository = inputSourceResolver,
                nativeImageProcessingRepository = imageProcessingStore
            )

            advanceUntilIdle()
            val batchId = viewModel.enqueueBatch(
                imagePath = source,
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false,
                outputDirectoryUri = null
            )
            assertNotNull(batchId)
            viewModel.startBatchQueue()
            advanceUntilIdle()

            val expectedCompareMap = mapOf(
                "content://outputs/p1.png" to "content://images/p1.png",
                "content://outputs/p2.png" to "content://images/p2.png",
                "content://outputs/p3.png" to "content://images/p3.png",
                "content://outputs/p4.png" to "content://images/p4.png"
            )
            val outcome = viewModel.uiState.value.lastRunOutcome
            assertNotNull(outcome)
            assertEquals(expectedCompareMap, outcome?.outputInputUris)
            assertEquals(expectedCompareMap, outcome?.resolvedCompareBeforeSources)
            assertEquals(expectedCompareMap, viewModel.uiState.value.queueItems.first().outputInputUris)
            assertEquals(expectedCompareMap, viewModel.compareBeforeSourcesForQueuedBatch(batchId!!))
        }

    @Test
    fun failedQueuedBatchPopulatesLastRunOutcomeAndAutoStartRetrySucceeds() =
        runTest(mainDispatcherRule.testDispatcher) {
            val source = "content://source/outcome-fail"
            val okUri = "content://images/ok.png"
            val failUri = "content://images/fail.png"
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register(source, listOf(okUri, failUri))
            }
            val imageProcessingStore = FakeImageProcessingStore().apply {
                failingUris += failUri
            }
            val viewModel = makeViewModel(
                inputSourceRepository = inputSourceResolver,
                nativeImageProcessingRepository = imageProcessingStore
            )

            advanceUntilIdle()
            val batchId = viewModel.enqueueBatch(
                imagePath = source,
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false,
                outputDirectoryUri = null
            )
            assertNotNull(batchId)
            viewModel.startBatchQueue()
            advanceUntilIdle()

            val failedOutcome = viewModel.uiState.value.lastRunOutcome
            assertNotNull(failedOutcome)
            assertEquals(batchId, failedOutcome?.batchId)
            assertEquals(ProcessingStatus.PARTIAL_FAILURE, failedOutcome?.status)
            assertEquals(1, failedOutcome?.completedItems)
            assertEquals(2, failedOutcome?.totalItems)
            assertEquals(1, failedOutcome?.failedItems)
            assertEquals(1, failedOutcome?.resolvedOutputUris?.size)
            assertNotNull(failedOutcome?.outputUri)
            assertEquals(okUri, failedOutcome?.inputUri)
            assertEquals(1, failedOutcome?.failureDetails?.size)
            assertTrue(failedOutcome?.lastErrorMessage?.contains("mock failure") == true)
            assertTrue(viewModel.uiState.value.canRetryFailedOnly)

            // Retry failed items with autoStart = true (as wired from HomeScreen):
            // clears stale failure outcome and completes the batch.
            imageProcessingStore.failingUris.clear()
            viewModel.retryQueuedBatchFailedOnly(batchId!!, autoStart = true)
            advanceUntilIdle()

            val retriedOutcome = viewModel.uiState.value.lastRunOutcome
            assertNotNull(retriedOutcome)
            assertEquals(ProcessingStatus.COMPLETED, retriedOutcome?.status)
            assertEquals(2, retriedOutcome?.completedItems)
            assertEquals(2, retriedOutcome?.totalItems)
            assertEquals(0, retriedOutcome?.failedItems)
            assertNull(retriedOutcome?.lastErrorMessage)
        }

    @Test
    fun partialFailurePreservesCommittedOutputsAndEmitsPartialCompletionSnapshot() =
        runTest(mainDispatcherRule.testDispatcher) {
            val source = "content://source/partial-multi"
            val ok1 = "content://images/ok1.png"
            val ok2 = "content://images/ok2.png"
            val fail1 = "content://images/fail1.png"
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register(source, listOf(ok1, ok2, fail1))
            }
            val imageProcessingStore = FakeImageProcessingStore().apply {
                failingUris += fail1
            }
            val coordinator = io.upix.service.ProcessingForegroundCoordinator(
                androidx.test.core.app.ApplicationProvider.getApplicationContext()
            )
            val completions = mutableListOf<io.upix.service.ForegroundCompletionSnapshot>()
            val collectorJob = launch(mainDispatcherRule.testDispatcher) {
                coordinator.completions.collect { completions += it }
            }
            try {
                val viewModel = makeViewModel(
                    inputSourceRepository = inputSourceResolver,
                    nativeImageProcessingRepository = imageProcessingStore,
                    foregroundCoordinator = coordinator
                )
                advanceUntilIdle()

                viewModel.startProcessing(
                    imagePath = source,
                    modelName = "Real-ESRGANv3-anime-x2",
                    distributedMode = false
                )
                advanceUntilIdle()

                val state = viewModel.uiState.value
                assertEquals(ProcessingStatus.PARTIAL_FAILURE, state.task?.status)
                val outcome = state.lastRunOutcome
                assertNotNull(outcome)
                assertEquals(ProcessingStatus.PARTIAL_FAILURE, outcome?.status)
                assertEquals(2, outcome?.completedItems)
                assertEquals(3, outcome?.totalItems)
                assertEquals(1, outcome?.failedItems)
                assertEquals(2, outcome?.resolvedOutputUris?.size)
                assertEquals(outcome?.resolvedOutputUris?.first(), outcome?.outputUri)
                assertEquals(ok1, outcome?.inputUri)
                assertEquals(2, outcome?.resolvedCompareBeforeSources?.size)
                assertEquals(1, outcome?.failureDetails?.size)
                assertEquals(fail1, outcome?.failureDetails?.first()?.uri)

                val completion = completions.lastOrNull()
                assertNotNull(completion)
                assertFalse(completion!!.completed)
                assertTrue(completion.partialFailure)
                assertFalse(completion.canceled)
                assertEquals(2, completion.completedItems)
                assertEquals(3, completion.totalItems)
                assertEquals(1, completion.failedItems)
                assertEquals(outcome?.resolvedOutputUris, completion.outputUris)
                assertEquals(outcome?.outputUri, completion.outputUri)
            } finally {
                collectorJob.cancel()
            }
        }

    @Test
    fun totalBatchFailureRemainsFailedWithEmptyOutputUris() =
        runTest(mainDispatcherRule.testDispatcher) {
            val source = "content://source/total-fail"
            val fail1 = "content://images/fail1.png"
            val fail2 = "content://images/fail2.png"
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register(source, listOf(fail1, fail2))
            }
            val imageProcessingStore = FakeImageProcessingStore().apply {
                failingUris += fail1
                failingUris += fail2
            }
            val viewModel = makeViewModel(
                inputSourceRepository = inputSourceResolver,
                nativeImageProcessingRepository = imageProcessingStore
            )
            advanceUntilIdle()

            viewModel.startProcessing(
                imagePath = source,
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false
            )
            advanceUntilIdle()

            val state = viewModel.uiState.value
            assertEquals(ProcessingStatus.FAILED, state.task?.status)
            val outcome = state.lastRunOutcome
            assertNotNull(outcome)
            assertEquals(ProcessingStatus.FAILED, outcome?.status)
            assertEquals(0, outcome?.completedItems)
            assertEquals(2, outcome?.totalItems)
            assertEquals(2, outcome?.failedItems)
            assertTrue(outcome?.resolvedOutputUris?.isEmpty() == true)
            assertNull(outcome?.outputUri)
        }

    @Test
    fun preflightModelNotFoundFailurePopulatesLastRunOutcome() =
        runTest(mainDispatcherRule.testDispatcher) {
            val viewModel = makeViewModel(
                stringProvider = StringProvider { _, args ->
                    "Model not found: ${args.joinToString()}"
                }
            )
            advanceUntilIdle()

            viewModel.startProcessing(
                imagePath = "content://images/missing-model.png",
                modelName = "NonExistent-Model-x4",
                distributedMode = false
            )
            advanceUntilIdle()

            val outcome = viewModel.uiState.value.lastRunOutcome
            assertNotNull(outcome)
            assertEquals(ProcessingStatus.FAILED, outcome?.status)
            assertEquals("NonExistent-Model-x4", outcome?.modelName)
            assertTrue(outcome?.lastErrorMessage?.contains("NonExistent-Model-x4") == true)
        }

    @Test
    fun multiImageBatchRecordsOrderedOutputUrisOnLastRunOutcomeAndQueueItem() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register(
                    "content://folder/batch-3",
                    listOf(
                        "content://images/first.png",
                        "content://images/second.png",
                        "content://images/third.png"
                    )
                )
            }
            val queueStore = FakeQueueStore()
            val viewModel = makeViewModel(
                inputSourceRepository = inputSourceResolver,
                queueRepository = queueStore
            )
            advanceUntilIdle()

            val batchId = viewModel.enqueueBatch(
                imagePath = "content://folder/batch-3",
                modelName = testModel().name,
                distributedMode = false,
                outputDirectoryUri = null
            )
            assertNotNull(batchId)

            viewModel.startBatchQueue()
            advanceUntilIdle()

            val expectedOutputs = listOf(
                "content://outputs/first.png",
                "content://outputs/second.png",
                "content://outputs/third.png"
            )
            val outcome = viewModel.uiState.value.lastRunOutcome
            assertNotNull(outcome)
            assertEquals(ProcessingStatus.COMPLETED, outcome?.status)
            assertEquals(3, outcome?.completedItems)
            assertEquals(expectedOutputs, outcome?.outputUris)
            assertEquals(expectedOutputs.first(), outcome?.outputUri)

            val queueItem = viewModel.uiState.value.queueItems.first { it.id == batchId }
            assertEquals(expectedOutputs, queueItem.outputUris)
            assertEquals(expectedOutputs, viewModel.outputUrisForQueuedBatch(batchId!!))

            val persistedItem = queueStore.loadQueue().items.first { it.id == batchId }
            assertEquals(expectedOutputs, persistedItem.outputUris)
            assertEquals(expectedOutputs.first(), persistedItem.lastOutputUri)
        }

    @Test
    fun multiImageBatchDefersQueuePersistenceUntilBatchEnd() =
        runTest(mainDispatcherRule.testDispatcher) {
            val itemCount = 25
            val inputUris = (1..itemCount).map { index -> "content://images/img_$index.png" }
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register("content://folder/batch-25", inputUris)
            }
            val queueStore = FakeQueueStore()
            val imageProcessingStore = FakeImageProcessingStore().apply {
                inputUris.forEach { uri ->
                    progressEventsByUri[uri] = listOf(
                        Triple(1, 25, 3),
                        Triple(1, 75, 1)
                    )
                }
            }
            val viewModel = makeViewModel(
                inputSourceRepository = inputSourceResolver,
                queueRepository = queueStore,
                nativeImageProcessingRepository = imageProcessingStore
            )
            advanceUntilIdle()

            val batchId = viewModel.enqueueBatch(
                imagePath = "content://folder/batch-25",
                modelName = testModel().name,
                distributedMode = false,
                outputDirectoryUri = null
            )
            assertNotNull(batchId)
            advanceUntilIdle()

            val persistCallsBeforeRun = queueStore.persistCallCount.get()
            viewModel.startBatchQueue()
            advanceUntilIdle()

            val persistCallsDuringRun = queueStore.persistCallCount.get() - persistCallsBeforeRun
            assertTrue(
                "Expected O(1) persistQueue calls during a $itemCount-image batch run, got $persistCallsDuringRun",
                persistCallsDuringRun <= 5
            )

            val expectedOutputs = (1..itemCount).map { index -> "content://outputs/img_$index.png" }
            val outcome = viewModel.uiState.value.lastRunOutcome
            assertNotNull(outcome)
            assertEquals(ProcessingStatus.COMPLETED, outcome?.status)
            assertEquals(itemCount, outcome?.completedItems)
            assertEquals(expectedOutputs, outcome?.outputUris)

            val queueItem = viewModel.uiState.value.queueItems.first { it.id == batchId }
            assertEquals(expectedOutputs, queueItem.outputUris)

            val persistedItem = queueStore.loadQueue().items.first { it.id == batchId }
            assertEquals(expectedOutputs, persistedItem.outputUris)
            assertEquals(expectedOutputs.first(), persistedItem.lastOutputUri)
        }

    @Test
    fun syncPendingQueueDefaultsUpdatesModelNameOnPendingOnlyAndRunsNewModel() =
        runTest(mainDispatcherRule.testDispatcher) {
            val modelA = testModel()
            val modelB = ModelInfo(
                name = "realesrgan-x4plus",
                scaleFactor = 4,
                totalSize = 2048L,
                paramPath = "/models/realesrgan-x4plus.param",
                binPath = "/models/realesrgan-x4plus.bin"
            )
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register("content://source/pending", listOf("content://images/pending.jpg"))
            }
            val imageProcessingStore = FakeImageProcessingStore()
            val queueStore = FakeQueueStore(
                ProcessingQueueSnapshot(
                    items = listOf(
                        PersistedQueueItem(
                            id = "completed-1",
                            source = "content://source/completed",
                            modelName = modelA.name,
                            distributedMode = false,
                            createdAtEpochMs = 1L,
                            status = PersistedQueueItemStatus.COMPLETED
                        ),
                        PersistedQueueItem(
                            id = "failed-1",
                            source = "content://source/failed",
                            modelName = modelA.name,
                            distributedMode = false,
                            createdAtEpochMs = 2L,
                            status = PersistedQueueItemStatus.FAILED,
                            lastErrorMessage = "boom"
                        ),
                        PersistedQueueItem(
                            id = "pending-1",
                            source = "content://source/pending",
                            modelName = modelA.name,
                            distributedMode = false,
                            createdAtEpochMs = 3L,
                            status = PersistedQueueItemStatus.PENDING
                        )
                    )
                )
            )
            val viewModel = makeViewModel(
                modelRepository = FakeModelProvider(modelA, modelB),
                inputSourceRepository = inputSourceResolver,
                queueRepository = queueStore,
                nativeImageProcessingRepository = imageProcessingStore
            )

            advanceUntilIdle()

            // Blank/null modelName should preserve existing modelName.
            viewModel.syncPendingQueueDefaults(
                distributedMode = false,
                outputDirectoryUri = null,
                overwriteOriginal = false,
                backupOriginal = true,
                processNestedFolders = true,
                skipSrMarkedInputs = true,
                modelName = "   "
            )
            assertEquals(
                modelA.name,
                viewModel.uiState.value.queueItems.first { it.id == "pending-1" }.modelName
            )

            // Non-blank modelName updates only PENDING items.
            viewModel.syncPendingQueueDefaults(
                distributedMode = false,
                outputDirectoryUri = null,
                overwriteOriginal = false,
                backupOriginal = true,
                processNestedFolders = true,
                skipSrMarkedInputs = true,
                modelName = "  ${modelB.name}  "
            )
            advanceUntilIdle()

            val itemsById = viewModel.uiState.value.queueItems.associateBy { it.id }
            assertEquals(modelA.name, itemsById.getValue("completed-1").modelName)
            assertEquals(modelA.name, itemsById.getValue("failed-1").modelName)
            assertEquals(modelB.name, itemsById.getValue("pending-1").modelName)

            val persistedById = queueStore.loadQueue().items.associateBy { it.id }
            assertEquals(modelA.name, persistedById.getValue("completed-1").modelName)
            assertEquals(modelA.name, persistedById.getValue("failed-1").modelName)
            assertEquals(modelB.name, persistedById.getValue("pending-1").modelName)

            viewModel.startBatchQueue()
            advanceUntilIdle()

            assertEquals(listOf(modelB.name), imageProcessingStore.openedModelNames)
            assertEquals(
                PersistedQueueItemStatus.COMPLETED,
                viewModel.uiState.value.queueItems.first { it.id == "pending-1" }.status
            )
        }

    @Test
    fun syncPendingQueueDefaultsLeavesRunningItemUntouched() =
        runTest(mainDispatcherRule.testDispatcher) {
            val modelA = testModel()
            val modelB = ModelInfo(
                name = "realesrgan-x4plus",
                scaleFactor = 4,
                totalSize = 2048L,
                paramPath = "/models/realesrgan-x4plus.param",
                binPath = "/models/realesrgan-x4plus.bin"
            )
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register("content://source/running", listOf("content://images/running.jpg"))
                register("content://source/pending", listOf("content://images/pending.jpg"))
            }
            val enteredLatch = java.util.concurrent.CountDownLatch(1)
            val releaseLatch = java.util.concurrent.CountDownLatch(1)
            val imageProcessingStore = FakeImageProcessingStore().apply {
                processBlocker = {
                    enteredLatch.countDown()
                    releaseLatch.await(5, java.util.concurrent.TimeUnit.SECONDS)
                }
            }
            val viewModel = makeViewModel(
                modelRepository = FakeModelProvider(modelA, modelB),
                inputSourceRepository = inputSourceResolver,
                nativeImageProcessingRepository = imageProcessingStore,
                defaultDispatcher = Dispatchers.Default
            )

            advanceUntilIdle()
            val runningId = requireNotNull(
                viewModel.enqueueBatch(
                    imagePath = "content://source/running",
                    modelName = modelA.name,
                    distributedMode = false,
                    outputDirectoryUri = null
                )
            )
            val pendingId = requireNotNull(
                viewModel.enqueueBatch(
                    imagePath = "content://source/pending",
                    modelName = modelA.name,
                    distributedMode = false,
                    outputDirectoryUri = null
                )
            )
            advanceUntilIdle()

            viewModel.startBatchQueue()
            advanceUntilIdle()
            // openSession 在真实 Default 线程完成后会切回测试调度器再进入 process()，
            // 需在等待进入闩时持续 pump advanceUntilIdle()，避免测试线程阻塞导致续体饿死。
            waitForTrue(pump = { advanceUntilIdle() }) { enteredLatch.count == 0L }
            assertEquals(
                PersistedQueueItemStatus.RUNNING,
                viewModel.uiState.value.queueItems.first { it.id == runningId }.status
            )

            viewModel.syncPendingQueueDefaults(
                distributedMode = false,
                outputDirectoryUri = null,
                overwriteOriginal = false,
                backupOriginal = true,
                processNestedFolders = true,
                skipSrMarkedInputs = true,
                modelName = modelB.name
            )

            val itemsById = viewModel.uiState.value.queueItems.associateBy { it.id }
            assertEquals(modelA.name, itemsById.getValue(runningId).modelName)
            assertEquals(modelB.name, itemsById.getValue(pendingId).modelName)

            imageProcessingStore.processBlocker = null
            releaseLatch.countDown()
            waitForTrue(pump = { advanceUntilIdle() }) {
                viewModel.uiState.value.queueItems.all { it.status == PersistedQueueItemStatus.COMPLETED }
            }
            assertEquals(listOf(modelA.name, modelB.name), imageProcessingStore.openedModelNames)
        }

    @Test
    fun syncPendingQueueDefaultsDeduplicatesCollidingPendingItemsAndPreservesCheckpointCheck() =
        runTest(mainDispatcherRule.testDispatcher) {
            val modelA = testModel()
            val modelB = ModelInfo(
                name = "realesrgan-x4plus",
                scaleFactor = 4,
                totalSize = 2048L,
                paramPath = "/models/realesrgan-x4plus.param",
                binPath = "/models/realesrgan-x4plus.bin"
            )
            val source = "content://source/shared"
            val checkpointStore = FakeCheckpointStore(
                ProcessingCheckpoint(
                    taskId = "task-cp-model-a",
                    source = source,
                    modelName = modelA.name,
                    distributedMode = false,
                    totalItems = 1,
                    completedItems = 0,
                    outputDirectory = "/tmp/out",
                    outputDirectoryUri = null,
                    createdAtEpochMs = 1L,
                    updatedAtEpochMs = 1L,
                    pendingItems = listOf(
                        ProcessingPendingItem(
                            uri = "content://images/shared.jpg",
                            displayName = "shared.jpg",
                            attempts = 1
                        )
                    ),
                    queueItemId = "pending-a"
                )
            )
            val queueStore = FakeQueueStore(
                ProcessingQueueSnapshot(
                    items = listOf(
                        PersistedQueueItem(
                            id = "pending-a",
                            source = source,
                            modelName = modelA.name,
                            distributedMode = false,
                            createdAtEpochMs = 1L,
                            status = PersistedQueueItemStatus.PENDING
                        ),
                        PersistedQueueItem(
                            id = "pending-b",
                            source = source,
                            modelName = modelB.name,
                            distributedMode = false,
                            createdAtEpochMs = 2L,
                            status = PersistedQueueItemStatus.PENDING
                        )
                    )
                )
            )
            val viewModel = makeViewModel(
                modelRepository = FakeModelProvider(modelA, modelB),
                checkpointRepository = checkpointStore,
                queueRepository = queueStore
            )

            advanceUntilIdle()

            viewModel.syncPendingQueueDefaults(
                distributedMode = false,
                outputDirectoryUri = null,
                overwriteOriginal = false,
                backupOriginal = true,
                processNestedFolders = true,
                skipSrMarkedInputs = true,
                modelName = modelB.name
            )
            advanceUntilIdle()

            // Duplicate pending item with identical config is collapsed; first item's ID is kept.
            assertEquals(1, viewModel.uiState.value.queueItems.size)
            val surviving = viewModel.uiState.value.queueItems.single()
            assertEquals("pending-a", surviving.id)
            assertEquals(modelB.name, surviving.modelName)

            // Resuming the old model-A checkpoint must NOT falsely complete the model-B pending item.
            viewModel.resumeLastProcessing()
            advanceUntilIdle()
            assertEquals(
                PersistedQueueItemStatus.PENDING,
                viewModel.uiState.value.queueItems.single().status
            )
        }

    // Blocks the test thread until condition holds; repository writes run on
    // Dispatchers.IO (a real thread pool under Robolectric), invisible to the
    // TestDispatcher that advanceUntilIdle drains. The chain estimate → state
    // → persist also hops back onto the test scheduler, so each poll must pump
    // it while yielding to the real IO threads.
    private fun waitForTrue(
        timeoutMs: Long = 5_000,
        pump: (() -> Unit)? = null,
        condition: () -> Boolean
    ) {
        val deadline = System.currentTimeMillis() + timeoutMs
        while (!condition()) {
            check(System.currentTimeMillis() < deadline) {
                "condition not met within ${timeoutMs}ms; queue file: ${dumpQueueFile()}"
            }
            pump?.invoke()
            Thread.sleep(10)
        }
    }

    @Test
    fun hasBackupForAndRestoreBackupUseLightweightEnumerationWithoutResolveScan() =
        runTest(mainDispatcherRule.testDispatcher) {
            val source = "content://images/folder"
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register(source, listOf("content://images/1.png", "content://images/2.png"))
            }
            val batchOutputStore = FakeBatchOutputStore(hasBackupForUris = setOf("content://images/2.png"))
            val viewModel = makeViewModel(
                inputSourceRepository = inputSourceResolver,
                batchOutputRepository = batchOutputStore
            )
            advanceUntilIdle()

            val hasBackup = viewModel.hasBackupFor(source, nested = true)
            assertTrue(hasBackup)
            assertEquals(1, inputSourceResolver.enumerateCallCount)
            assertEquals(0, inputSourceResolver.resolveCallCount)

            var restoredCount = -1
            var failedCount = -1
            viewModel.restoreBackup(source, nested = true) { restored, failed ->
                restoredCount = restored
                failedCount = failed
            }
            advanceUntilIdle()

            assertEquals(1, restoredCount)
            assertEquals(0, failedCount)
            assertEquals(2, inputSourceResolver.enumerateCallCount)
            assertEquals(0, inputSourceResolver.resolveCallCount)
        }

    @Test
    fun enqueueBatchUsesLightweightEnumerationForExpectedItems() =
        runTest(mainDispatcherRule.testDispatcher) {
            val source = "content://images/queue-folder"
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register(
                    source,
                    listOf("content://images/a.png", "content://images/b.jpg", "content://images/c.webp")
                )
            }
            val viewModel = makeViewModel(inputSourceRepository = inputSourceResolver)
            advanceUntilIdle()

            val batchId = viewModel.enqueueBatch(
                imagePath = source,
                modelName = testModel().name,
                distributedMode = false,
                outputDirectoryUri = null
            )
            advanceUntilIdle()

            assertNotNull(batchId)
            val summary = viewModel.uiState.value.queueItems.single { it.id == batchId }
            assertEquals(3, summary.expectedItems)
            assertEquals(1, inputSourceResolver.enumerateCallCount)
            assertEquals(0, inputSourceResolver.resolveCallCount)
        }

    @Test
    fun filterSrMarkedBoundsConcurrencyAndPreservesDeterministicOrder() = kotlinx.coroutines.runBlocking {
        val source = "content://images/concurrent-folder"
        val uris = (1..16).map { index -> "content://images/img_%02d.png".format(index) }
        val inputSourceResolver = FakeInputSourceResolver().apply {
            register(source, uris)
        }
        val logRepository = LogRepository()
        val inFlight = java.util.concurrent.atomic.AtomicInteger(0)
        val maxConcurrent = java.util.concurrent.atomic.AtomicInteger(0)

        val planner = ProcessingRunPlanner(
            inputSourceRepository = inputSourceResolver,
            batchOutputRepository = FakeBatchOutputStore(),
            checkpointRepository = FakeCheckpointStore(null),
            logRepository = logRepository,
            probeSrMarker = { input ->
                val active = inFlight.incrementAndGet()
                maxConcurrent.accumulateAndGet(active, ::maxOf)
                try {
                    Thread.sleep(15L)
                    val number = input.displayName.removePrefix("img_").removeSuffix(".png").toInt()
                    if (number % 3 == 0) {
                        io.upix.data.repository.SrMarkerInfo(
                            model = "Real-ESRGANv3-anime-x2",
                            scale = 2,
                            timestampSec = 1_700_000_000L + number
                        )
                    } else {
                        null
                    }
                } finally {
                    inFlight.decrementAndGet()
                }
            }
        )

        val setup = kotlinx.coroutines.withContext(kotlinx.coroutines.Dispatchers.IO) {
            planner.buildRunSetup(
                imagePath = source,
                modelName = testModel().name,
                requestedOutputDirectoryUri = null,
                overwriteOriginal = false,
                backupOriginal = true,
                processNestedFolders = true,
                skipSrMarkedInputs = true,
                resumeCheckpoint = null,
                retryFailedOnly = false,
                resumePendingUris = null
            )
        }

        assertNotNull(setup)
        requireNotNull(setup)
        assertTrue(
            "Expected bounded concurrency <= ${ProcessingRunPlanner.SR_MARKER_PROBE_CONCURRENCY}, got ${maxConcurrent.get()}",
            maxConcurrent.get() <= ProcessingRunPlanner.SR_MARKER_PROBE_CONCURRENCY
        )
        assertTrue(
            "Expected concurrent probing (> 1 worker), got ${maxConcurrent.get()}",
            maxConcurrent.get() > 1
        )
        assertEquals(5, setup.skippedItems)
        assertEquals(11, setup.pendingImages.size)
        assertEquals(
            (1..16).filter { it % 3 != 0 }.map { "img_%02d.png".format(it) },
            setup.pendingImages.map { it.displayName }
        )
        val skipLogs = logRepository.logs.value
            .map { it.message }
            .filter { it.startsWith("Skipped already-upscaled input:") }
        assertEquals(
            listOf(3, 6, 9, 12, 15).map { number ->
                "Skipped already-upscaled input: img_%02d.png (model=Real-ESRGANv3-anime-x2 scale=2x ts=${1_700_000_000L + number})".format(number)
            },
            skipLogs
        )
    }

    @Test
    fun largeBatchWritesSingleBaseSnapshotAndLinearJournalBytes() = runTest(mainDispatcherRule.testDispatcher) {
        val itemCount = 500
        val source = "content://source/large-batch-500"
        val uris = (1..itemCount).map { index ->
            "content://images/batch_item_%04d.png".format(index)
        }
        val context = RuntimeEnvironment.getApplication()
        val checkpointFile = File(context.filesDir, "processing_checkpoint.json")
        val journalFile = File(context.filesDir, "processing_checkpoint.journal")
        val realRepo = ProcessingCheckpointRepository(
            context = context,
            logRepository = LogRepository(),
            ioDispatcher = mainDispatcherRule.testDispatcher
        )
        var persistCallCount = 0
        var deltaCallCount = 0
        var clearCallCount = 0
        var baseSnapshotBytes = 0L
        var peakJournalBytes = 0L

        val measuringStore = object : ProcessingCheckpointStore {
            override val checkpoint: StateFlow<ProcessingCheckpoint?>
                get() = realRepo.checkpoint

            override suspend fun persistCheckpoint(checkpoint: ProcessingCheckpoint) {
                persistCallCount += 1
                realRepo.persistCheckpoint(checkpoint)
                if (baseSnapshotBytes == 0L && checkpointFile.exists()) {
                    baseSnapshotBytes = checkpointFile.length()
                }
            }

            override suspend fun appendCheckpointDelta(delta: ProcessingCheckpointDelta) {
                deltaCallCount += 1
                realRepo.appendCheckpointDelta(delta)
                if (journalFile.exists()) {
                    peakJournalBytes = maxOf(peakJournalBytes, journalFile.length())
                }
            }

            override suspend fun loadCheckpoint(): ProcessingCheckpoint? = realRepo.loadCheckpoint()

            override suspend fun clearCheckpoint() {
                clearCallCount += 1
                realRepo.clearCheckpoint()
            }
        }

        val inputSourceResolver = FakeInputSourceResolver().apply {
            register(source, uris)
        }
        val imageProcessingStore = FakeImageProcessingStore()
        val viewModel = makeViewModel(
            inputSourceRepository = inputSourceResolver,
            checkpointRepository = measuringStore,
            nativeImageProcessingRepository = imageProcessingStore
        )

        try {
            viewModel.startProcessing(
                imagePath = source,
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false,
                outputDirectoryUri = null
            )
            advanceUntilIdle()

            assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
            assertEquals(itemCount, viewModel.uiState.value.task?.completedItems)
            assertEquals(1, persistCallCount)
            assertEquals(itemCount, deltaCallCount)
            assertEquals(1, clearCallCount)
            assertTrue("Expected non-empty base snapshot", baseSnapshotBytes > 0L)
            assertTrue("Expected non-empty delta journal", peakJournalBytes > 0L)
            // O(N^2) per-image full rewrites would write ~N/2 * baseSnapshotBytes (~250x).
            // Append-only deltas stay strictly linear (~1-2x baseSnapshotBytes for 500 items).
            assertTrue(
                "Expected O(N) journal bytes ($peakJournalBytes) << O(N^2) rewrites (base=$baseSnapshotBytes)",
                peakJournalBytes < baseSnapshotBytes * 4
            )
            assertFalse(checkpointFile.exists())
            assertFalse(journalFile.exists())
        } finally {
            realRepo.clearCheckpoint()
        }
    }

    private fun dumpQueueFile(): String {
        val context = RuntimeEnvironment.getApplication()
        val queueFile = File(context.filesDir, "processing_queue.json")
        return if (queueFile.exists()) queueFile.readText() else "<missing>"
    }

    private fun testModel() = ModelInfo(
        name = "Real-ESRGANv3-anime-x2",
        scaleFactor = 2,
        totalSize = 1024L,
        paramPath = "/models/Real-ESRGANv3-anime-x2.param",
        binPath = "/models/Real-ESRGANv3-anime-x2.bin"
    )

    @Test
    fun localSingleImageStreamsPhasesAndNullableProgress() = runTest(mainDispatcherRule.testDispatcher) {
        val source = "content://images/single.jpg"
        val inputSourceResolver = FakeInputSourceResolver().apply {
            register(source, listOf(source))
        }
        val observedPhases = mutableListOf<LocalItemPhase?>()
        val observedProgress = mutableListOf<Float?>()
        val observedEtas = mutableListOf<Int?>()

        lateinit var viewModel: ProcessingViewModel
        val imageProcessingStore = FakeImageProcessingStore().apply {
            onOpenSession = {
                val task = viewModel.uiState.value.task
                observedPhases += task?.localPhase
                observedProgress += task?.progress
                observedEtas += task?.localItemEtaSeconds
            }
            progressEventsByUri[source] = listOf(
                Triple(0, 42, 8),
                Triple(1, 100, 0)
            )
            onAfterProgressEvent = {
                val task = viewModel.uiState.value.task
                observedPhases += task?.localPhase
                observedProgress += task?.progress
                observedEtas += task?.localItemEtaSeconds
            }
        }

        viewModel = makeViewModel(
            inputSourceRepository = inputSourceResolver,
            nativeImageProcessingRepository = imageProcessingStore
        )

        viewModel.startProcessing(
            imagePath = source,
            modelName = "Real-ESRGANv3-anime-x2",
            distributedMode = false
        )
        // Initial RUNNING placeholder before IO planning runs: PREPARING with null progress.
        assertEquals(LocalItemPhase.PREPARING, viewModel.uiState.value.task?.localPhase)
        assertNull(viewModel.uiState.value.task?.progress)

        advanceUntilIdle()

        assertEquals(
            listOf(
                LocalItemPhase.LOADING_MODEL,
                LocalItemPhase.INFERENCE,
                LocalItemPhase.ENCODING
            ),
            observedPhases
        )
        assertNull(observedProgress[0])
        assertEquals(0.42f, observedProgress[1]!!, 0.001f)
        assertEquals(1.0f, observedProgress[2]!!, 0.001f)
        assertEquals(listOf(null, 8, null), observedEtas)

        val finalTask = viewModel.uiState.value.task
        assertNotNull(finalTask)
        assertEquals(ProcessingStatus.COMPLETED, finalTask?.status)
        assertEquals(1.0f, finalTask?.progress!!, 0.001f)
        assertNull(finalTask.localPhase)
        assertNull(finalTask.localItemProgress)
        assertNull(finalTask.localItemEtaSeconds)
    }

    @Test
    fun localMultiImageBatchCombinesCompletedAndActiveItemFraction() = runTest(mainDispatcherRule.testDispatcher) {
        val folder = "content://source/tree"
        val firstUri = "content://images/first.jpg"
        val secondUri = "content://images/second.jpg"
        val inputSourceResolver = FakeInputSourceResolver().apply {
            register(folder, listOf(firstUri, secondUri))
        }
        val recordedProgress = mutableListOf<Float?>()
        lateinit var viewModel: ProcessingViewModel
        val imageProcessingStore = FakeImageProcessingStore().apply {
            progressEventsByUri[firstUri] = listOf(Triple(0, 50, 4))
            progressEventsByUri[secondUri] = listOf(Triple(0, 50, 2))
            onAfterProgressEvent = {
                recordedProgress += viewModel.uiState.value.task?.progress
            }
        }

        viewModel = makeViewModel(
            inputSourceRepository = inputSourceResolver,
            nativeImageProcessingRepository = imageProcessingStore
        )

        viewModel.startProcessing(
            imagePath = folder,
            modelName = "Real-ESRGANv3-anime-x2",
            distributedMode = false
        )
        advanceUntilIdle()

        // 2 images: 50% of image 1 = 0.25, 50% of image 2 = (1 + 0.5) / 2 = 0.75.
        assertEquals(2, recordedProgress.size)
        assertEquals(0.25f, recordedProgress[0]!!, 0.001f)
        assertEquals(0.75f, recordedProgress[1]!!, 0.001f)
        assertEquals(1.0f, viewModel.uiState.value.task?.progress!!, 0.001f)
    }

    @Test
    fun localProgressProjectsNullableOverallPercentAndPhaseToForegroundCoordinator() =
        runTest(mainDispatcherRule.testDispatcher) {
            val source = "content://images/projected.jpg"
            val inputSourceResolver = FakeInputSourceResolver().apply {
                register(source, listOf(source))
            }
            val coordinator = ProcessingForegroundCoordinator(RuntimeEnvironment.getApplication())
            val snapshots = mutableListOf<ForegroundProgressSnapshot>()
            val imageProcessingStore = FakeImageProcessingStore().apply {
                progressEventsByUri[source] = listOf(
                    Triple(0, 42, 8),
                    Triple(1, 100, 0)
                )
            }

            val viewModel = makeViewModel(
                inputSourceRepository = inputSourceResolver,
                nativeImageProcessingRepository = imageProcessingStore,
                foregroundCoordinator = coordinator
            )

            val collectorJob = backgroundScope.launch {
                coordinator.state.collect { snapshot ->
                    if (snapshot.active) {
                        snapshots += snapshot
                    }
                }
            }

            viewModel.startProcessing(
                imagePath = source,
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = false
            )
            advanceUntilIdle()
            collectorJob.cancel()

            assertTrue(
                "Expected indeterminate snapshot with null overallProgressPercent during setup/load",
                snapshots.any {
                    !it.remoteMode &&
                        (it.localPhase == LocalItemPhase.PREPARING ||
                            it.localPhase == LocalItemPhase.LOADING_MODEL) &&
                        it.overallProgressPercent == null
                }
            )
            assertFalse(coordinator.state.value.active)
            assertEquals(100, coordinator.state.value.overallProgressPercent)
        }

    @Test
    fun remotePhaseProjectsToForegroundCoordinatorAndClearsWhenCancelingOrLocal() =
        runTest(mainDispatcherRule.testDispatcher) {
            val coordinator = ProcessingForegroundCoordinator(RuntimeEnvironment.getApplication())
            val viewModel = makeViewModel(foregroundCoordinator = coordinator)
            advanceUntilIdle()

            val baseTask = ProcessingTask(
                id = "remote-proj-1",
                imagePath = "content://images/remote.jpg",
                modelName = "Real-ESRGANv3-anime-x2",
                distributedMode = true,
                currentItemName = "remote.jpg",
                totalItems = 2,
                remotePhase = RemoteItemPhase.UPLOADING,
                progress = 0.0f,
                status = ProcessingStatus.RUNNING
            )

            viewModel.updateUiState {
                it.copy(isProcessing = true, task = baseTask)
            }
            runCurrent()
            assertTrue(coordinator.state.value.active)
            assertTrue(coordinator.state.value.remoteMode)
            assertEquals(RemoteItemPhase.UPLOADING, coordinator.state.value.remotePhase)

            viewModel.updateUiState {
                it.copy(
                    task = baseTask.copy(
                        remotePhase = RemoteItemPhase.INFERENCE,
                        remoteItemProgress = 0.55f,
                        remoteItemEtaSeconds = 12
                    )
                )
            }
            runCurrent()
            assertEquals(RemoteItemPhase.INFERENCE, coordinator.state.value.remotePhase)
            assertEquals(55, coordinator.state.value.remoteInferencePercent)
            assertEquals(12, coordinator.state.value.remoteEtaSeconds)

            viewModel.updateUiState {
                it.copy(
                    task = baseTask.copy(
                        remotePhase = RemoteItemPhase.ENCODING,
                        remoteItemProgress = null,
                        remoteItemEtaSeconds = null
                    )
                )
            }
            runCurrent()
            assertEquals(RemoteItemPhase.ENCODING, coordinator.state.value.remotePhase)
            assertNull(coordinator.state.value.remoteInferencePercent)

            viewModel.updateUiState {
                it.copy(task = baseTask.copy(remotePhase = null))
            }
            runCurrent()
            assertNull(coordinator.state.value.remotePhase)

            // Canceling clears remotePhase in ForegroundProgressSnapshot.
            viewModel.updateUiState {
                it.copy(
                    task = baseTask.copy(
                        remotePhase = RemoteItemPhase.INFERENCE,
                        status = ProcessingStatus.CANCELING
                    )
                )
            }
            runCurrent()
            assertTrue(coordinator.state.value.isCanceling)
            assertNull(coordinator.state.value.remotePhase)

            // Local mode clears remotePhase even if task.remotePhase is non-null.
            viewModel.updateUiState {
                it.copy(
                    task = baseTask.copy(
                        distributedMode = false,
                        remotePhase = RemoteItemPhase.UPLOADING,
                        status = ProcessingStatus.RUNNING
                    )
                )
            }
            runCurrent()
            assertFalse(coordinator.state.value.remoteMode)
            assertNull(coordinator.state.value.remotePhase)
        }

    @Test
    fun localBatchSkipsPrefetchUnderConserveAndAppliesShortDelay() = runTest(mainDispatcherRule.testDispatcher) {
        val inputResolver = FakeInputSourceResolver().apply {
            register("content://source/conserve", listOf("content://images/a.jpg", "content://images/b.jpg"))
        }
        val prefetchedUris = mutableListOf<String>()
        val imageStore = FakeImageProcessingStore().apply {
            onPrefetch = { prefetchedUris += it.uri.toString() }
        }
        val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.CONSERVE)
        val policy = LocalBatchPacingPolicy(conserveDelayMs = 1_500L, coolingMaxWaitMs = 10_000L)

        val viewModel = makeViewModel(
            inputSourceRepository = inputResolver,
            nativeImageProcessingRepository = imageStore,
            devicePowerMonitor = powerSource,
            localBatchPacingPolicy = policy
        )

        viewModel.startProcessing(
            imagePath = "content://source/conserve",
            modelName = testModel().name,
            distributedMode = false
        )
        runCurrent()

        // First item completed, now pacing in CONSERVE delay before second item.
        assertEquals(listOf("content://images/a.jpg"), imageStore.processedUris)
        assertTrue("Prefetch must be skipped in CONSERVE tier", prefetchedUris.isEmpty())
        assertEquals(1, powerSource.startCount)
        assertEquals(0, powerSource.closeCount)

        advanceTimeBy(1_500L)
        advanceUntilIdle()

        assertEquals(listOf("content://images/a.jpg", "content://images/b.jpg"), imageStore.processedUris)
        assertTrue(prefetchedUris.isEmpty())
        assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
        assertEquals(1, powerSource.closeCount)
    }

    @Test
    fun localBatchEnablesPrefetchInNormalTier() = runTest(mainDispatcherRule.testDispatcher) {
        val inputResolver = FakeInputSourceResolver().apply {
            register("content://source/normal", listOf("content://images/n1.jpg", "content://images/n2.jpg"))
        }
        val prefetchedUris = mutableListOf<String>()
        val imageStore = FakeImageProcessingStore().apply {
            onPrefetch = { prefetchedUris += it.uri.toString() }
        }
        val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.NORMAL)

        val viewModel = makeViewModel(
            inputSourceRepository = inputResolver,
            nativeImageProcessingRepository = imageStore,
            devicePowerMonitor = powerSource
        )

        viewModel.startProcessing(
            imagePath = "content://source/normal",
            modelName = testModel().name,
            distributedMode = false
        )
        advanceUntilIdle()

        assertEquals(listOf("content://images/n2.jpg"), prefetchedUris)
        assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
        assertEquals(1, powerSource.startCount)
        assertEquals(1, powerSource.closeCount)
    }

    @Test
    fun localBatchCoolingWaitsEmitsCoolingDownAndResumesWhenTemperatureDrops() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputResolver = FakeInputSourceResolver().apply {
                register("content://source/cooling", listOf("content://images/c1.jpg", "content://images/c2.jpg"))
            }
            val prefetchedUris = mutableListOf<String>()
            val imageStore = FakeImageProcessingStore().apply {
                onPrefetch = { prefetchedUris += it.uri.toString() }
            }
            val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.COOLING)
            val policy = LocalBatchPacingPolicy(conserveDelayMs = 1_500L, coolingMaxWaitMs = 15_000L)

            val viewModel = makeViewModel(
                inputSourceRepository = inputResolver,
                nativeImageProcessingRepository = imageStore,
                devicePowerMonitor = powerSource,
                localBatchPacingPolicy = policy
            )

            viewModel.startProcessing(
                imagePath = "content://source/cooling",
                modelName = testModel().name,
                distributedMode = false
            )
            runCurrent()

            assertEquals(listOf("content://images/c1.jpg"), imageStore.processedUris)
            assertTrue(prefetchedUris.isEmpty())
            assertEquals(LocalItemPhase.COOLING_DOWN, viewModel.uiState.value.task?.localPhase)
            assertTrue(viewModel.uiState.value.isProcessing)

            // Cooling down before the 15s timeout immediately resumes the next item.
            advanceTimeBy(2_000L)
            powerSource.setTier(DevicePowerTier.NORMAL)
            advanceUntilIdle()

            assertEquals(listOf("content://images/c1.jpg", "content://images/c2.jpg"), imageStore.processedUris)
            assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
            assertTrue(currentTime < 15_000L)
            assertEquals(1, powerSource.closeCount)
        }

    @Test
    fun localBatchCoolingPausesThermalAfterBoundedTimeoutWhenStillCooling() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputResolver = FakeInputSourceResolver().apply {
                register("content://source/cooling-timeout", listOf("content://images/w1.jpg", "content://images/w2.jpg"))
            }
            val checkpointStore = FakeCheckpointStore(null)
            val imageStore = FakeImageProcessingStore()
            val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.COOLING)
            val policy = LocalBatchPacingPolicy(
                conserveDelayMs = 1_500L,
                coolingMaxWaitMs = 15_000L,
                coolingPollIntervalMs = 2_000L
            )

            val viewModel = makeViewModel(
                inputSourceRepository = inputResolver,
                checkpointRepository = checkpointStore,
                nativeImageProcessingRepository = imageStore,
                devicePowerMonitor = powerSource,
                localBatchPacingPolicy = policy
            )

            viewModel.startProcessing(
                imagePath = "content://source/cooling-timeout",
                modelName = testModel().name,
                distributedMode = false
            )
            runCurrent()

            assertEquals(LocalItemPhase.COOLING_DOWN, viewModel.uiState.value.task?.localPhase)
            assertEquals(listOf("content://images/w1.jpg"), imageStore.processedUris)

            // Bounded cooldown window ends while still COOLING: pause cleanly instead of resuming hot.
            advanceTimeBy(15_000L)
            advanceUntilIdle()

            assertEquals(listOf("content://images/w1.jpg"), imageStore.processedUris)
            assertEquals(ProcessingStatus.PAUSED_THERMAL, viewModel.uiState.value.task?.status)
            assertFalse(viewModel.uiState.value.isProcessing)
            assertEquals(1, viewModel.uiState.value.task?.completedItems)
            assertEquals(1, viewModel.uiState.value.task?.pendingItems)
            assertEquals(0, viewModel.uiState.value.task?.failedItems)
            assertEquals(1, powerSource.closeCount)

            val outcome = viewModel.uiState.value.lastRunOutcome
            assertNotNull(outcome)
            assertEquals(ProcessingStatus.PAUSED_THERMAL, outcome?.status)
            assertEquals(1, outcome?.completedItems)
            assertEquals(2, outcome?.totalItems)
            assertEquals(1, outcome?.pendingItems)
            assertEquals(0, outcome?.failedItems)

            val savedCheckpoint = checkpointStore.loadCheckpoint()
            assertNotNull(savedCheckpoint)
            assertTrue(savedCheckpoint?.pausedThermal == true)
            assertEquals(1, savedCheckpoint?.completedItems)
            assertEquals(
                listOf("content://images/w2.jpg"),
                savedCheckpoint?.pendingItems?.map { it.uri }
            )
        }

    @Test
    fun localBatchCoolingPollsSampleBetweenItemsAndResumesEarlyOnHeadroomRecovery() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputResolver = FakeInputSourceResolver().apply {
                register("content://source/cooling-poll", listOf("content://images/h1.jpg", "content://images/h2.jpg"))
            }
            val imageStore = FakeImageProcessingStore()
            val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.COOLING).apply {
                // Calls 1 & 2 are pre-start/item-0 checks, call 3 is entering paceBetweenLocalItems,
                // call 4 is the first poll (still COOLING), call 5 is the second poll (recovers to NORMAL).
                onSampleBetweenItems = { sampleIndex ->
                    if (sampleIndex >= 5) {
                        DevicePowerTier.NORMAL
                    } else {
                        DevicePowerTier.COOLING
                    }
                }
            }
            val policy = LocalBatchPacingPolicy(
                conserveDelayMs = 1_500L,
                coolingMaxWaitMs = 15_000L,
                coolingPollIntervalMs = 2_000L
            )

            val viewModel = makeViewModel(
                inputSourceRepository = inputResolver,
                nativeImageProcessingRepository = imageStore,
                devicePowerMonitor = powerSource,
                localBatchPacingPolicy = policy
            )

            viewModel.startProcessing(
                imagePath = "content://source/cooling-poll",
                modelName = testModel().name,
                distributedMode = false
            )
            runCurrent()

            assertEquals(LocalItemPhase.COOLING_DOWN, viewModel.uiState.value.task?.localPhase)
            assertEquals(listOf("content://images/h1.jpg"), imageStore.processedUris)

            // First poll at 2s still COOLING; second poll at 4s recovers via sampleBetweenItems().
            advanceTimeBy(4_000L)
            advanceUntilIdle()

            assertEquals(listOf("content://images/h1.jpg", "content://images/h2.jpg"), imageStore.processedUris)
            assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
            assertTrue("Expected early resume before coolingMaxWaitMs, was $currentTime", currentTime < 15_000L)
            assertTrue("Expected periodic sampleBetweenItems() polls", powerSource.sampleCount >= 5)
            assertEquals(1, powerSource.closeCount)
        }

    @Test
    fun singleImageLocalRunCriticalThermalMidProcessCancelsSessionDeletesPartialOutputAndPausesThermal() =
        runTest(mainDispatcherRule.testDispatcher) {
            val source = "content://source/single-mid-critical"
            val onlyUri = "content://images/single_critical.jpg"
            val inputResolver = FakeInputSourceResolver().apply {
                register(source, listOf(onlyUri))
            }
            val checkpointStore = FakeCheckpointStore(null)
            val batchOutputStore = FakeBatchOutputStore()
            val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.NORMAL)
            val cancelObservedLatch = java.util.concurrent.CountDownLatch(1)
            var partialStagingFile: File? = null

            val imageStore = FakeImageProcessingStore().apply {
                returnCancellationOnCancel = true
                onSessionCancel = { cancelObservedLatch.countDown() }
                onProcessStart = { _, outputFile ->
                    outputFile.parentFile?.mkdirs()
                    outputFile.writeBytes(byteArrayOf(0x09, 0x0A))
                    partialStagingFile = outputFile
                }
                processBlocker = {
                    cancelObservedLatch.await(5, java.util.concurrent.TimeUnit.SECONDS)
                }
            }

            val viewModel = makeViewModel(
                inputSourceRepository = inputResolver,
                batchOutputRepository = batchOutputStore,
                checkpointRepository = checkpointStore,
                nativeImageProcessingRepository = imageStore,
                devicePowerMonitor = powerSource,
                defaultDispatcher = Dispatchers.Default,
                ioDispatcher = Dispatchers.IO
            )

            advanceUntilIdle()
            viewModel.startProcessing(
                imagePath = source,
                modelName = testModel().name,
                distributedMode = false
            )
            waitForTrue(pump = { advanceUntilIdle() }) { imageStore.processingEntered }

            powerSource.setTier(DevicePowerTier.CRITICAL)
            assertTrue(
                "Mid-image CRITICAL must invoke ImageProcessingSession.cancel()",
                cancelObservedLatch.await(2, java.util.concurrent.TimeUnit.SECONDS)
            )
            waitForTrue(pump = { advanceUntilIdle() }) {
                imageStore.closeCalls.get() == 1 && !viewModel.isProcessingJobActive()
            }

            assertEquals(1, imageStore.cancelCalls.get())
            assertNotNull(partialStagingFile)
            assertFalse(
                "Partial staging output file must be deleted after mid-image thermal abort",
                partialStagingFile!!.exists()
            )
            assertEquals(ProcessingStatus.PAUSED_THERMAL, viewModel.uiState.value.task?.status)
            assertFalse(viewModel.uiState.value.isProcessing)
            assertEquals(0, viewModel.uiState.value.task?.completedItems)
            assertEquals(1, viewModel.uiState.value.task?.pendingItems)
            assertEquals(0, viewModel.uiState.value.task?.failedItems)
            assertTrue(viewModel.uiState.value.task?.failureDetails.orEmpty().isEmpty())
            assertEquals(1, powerSource.closeCount)

            val savedCheckpoint = checkpointStore.loadCheckpoint()
            assertNotNull(savedCheckpoint)
            assertTrue(savedCheckpoint?.pausedThermal == true)
            assertEquals(0, savedCheckpoint?.completedItems)
            assertEquals(listOf(onlyUri), savedCheckpoint?.pendingItems?.map { it.uri })
            assertTrue(savedCheckpoint?.failureDetails.orEmpty().isEmpty())
        }

    @Test
    fun multiImageLocalBatchCriticalThermalMidProcessPreservesCompletedAndLeavesInterruptedPending() =
        runTest(mainDispatcherRule.testDispatcher) {
            val source = "content://source/batch-mid-critical"
            val firstUri = "content://images/mid1.jpg"
            val secondUri = "content://images/mid2.jpg"
            val thirdUri = "content://images/mid3.jpg"
            val inputResolver = FakeInputSourceResolver().apply {
                register(source, listOf(firstUri, secondUri, thirdUri))
            }
            val checkpointStore = FakeCheckpointStore(null)
            val batchOutputStore = FakeBatchOutputStore()
            val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.NORMAL)
            val secondStartedLatch = java.util.concurrent.CountDownLatch(1)
            val cancelObservedLatch = java.util.concurrent.CountDownLatch(1)
            var secondPartialFile: File? = null

            val imageStore = FakeImageProcessingStore().apply {
                returnCancellationOnCancel = true
                onSessionCancel = { cancelObservedLatch.countDown() }
                onProcessStart = { input, outputFile ->
                    if (input.uri.toString() == secondUri) {
                        outputFile.parentFile?.mkdirs()
                        outputFile.writeBytes(byteArrayOf(0x0B))
                        secondPartialFile = outputFile
                        secondStartedLatch.countDown()
                    }
                }
                processBlockerForUri = { uri ->
                    if (uri == secondUri) {
                        cancelObservedLatch.await(5, java.util.concurrent.TimeUnit.SECONDS)
                    }
                }
            }

            val viewModel = makeViewModel(
                inputSourceRepository = inputResolver,
                batchOutputRepository = batchOutputStore,
                checkpointRepository = checkpointStore,
                nativeImageProcessingRepository = imageStore,
                devicePowerMonitor = powerSource,
                defaultDispatcher = Dispatchers.Default,
                ioDispatcher = Dispatchers.IO
            )

            advanceUntilIdle()
            viewModel.startProcessing(
                imagePath = source,
                modelName = testModel().name,
                distributedMode = false
            )
            waitForTrue(pump = { advanceUntilIdle() }) {
                secondStartedLatch.count == 0L
            }

            powerSource.setTier(DevicePowerTier.CRITICAL)
            assertTrue(
                "Mid-image CRITICAL must invoke ImageProcessingSession.cancel()",
                cancelObservedLatch.await(2, java.util.concurrent.TimeUnit.SECONDS)
            )
            waitForTrue(pump = { advanceUntilIdle() }) {
                imageStore.closeCalls.get() == 1 && !viewModel.isProcessingJobActive()
            }

            assertEquals(listOf(firstUri), imageStore.processedUris)
            assertNotNull(secondPartialFile)
            assertFalse(
                "Partial staging output file for interrupted item must be deleted",
                secondPartialFile!!.exists()
            )
            assertEquals(ProcessingStatus.PAUSED_THERMAL, viewModel.uiState.value.task?.status)
            assertFalse(viewModel.uiState.value.isProcessing)
            assertEquals(1, viewModel.uiState.value.task?.completedItems)
            assertEquals(2, viewModel.uiState.value.task?.pendingItems)
            assertEquals(0, viewModel.uiState.value.task?.failedItems)
            assertTrue(viewModel.uiState.value.task?.failureDetails.orEmpty().isEmpty())
            assertEquals(1, powerSource.closeCount)

            val savedCheckpoint = checkpointStore.loadCheckpoint()
            assertNotNull(savedCheckpoint)
            assertTrue(savedCheckpoint?.pausedThermal == true)
            assertEquals(1, savedCheckpoint?.completedItems)
            assertEquals(
                listOf(secondUri, thirdUri),
                savedCheckpoint?.pendingItems?.map { it.uri }
            )
            assertTrue(savedCheckpoint?.failureDetails.orEmpty().isEmpty())
        }

    @Test
    fun userCancelDuringActiveLocalInferenceTakesPrecedenceOverThermalCritical() =
        runTest(mainDispatcherRule.testDispatcher) {
            val source = "content://source/user-cancel-precedence"
            val onlyUri = "content://images/user_cancel.jpg"
            val inputResolver = FakeInputSourceResolver().apply {
                register(source, listOf(onlyUri))
            }
            val checkpointStore = FakeCheckpointStore(null)
            val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.NORMAL)
            val cancelObservedLatch = java.util.concurrent.CountDownLatch(1)

            val imageStore = FakeImageProcessingStore().apply {
                returnCancellationOnCancel = true
                onSessionCancel = { cancelObservedLatch.countDown() }
                processBlocker = {
                    cancelObservedLatch.await(5, java.util.concurrent.TimeUnit.SECONDS)
                }
            }

            val viewModel = makeViewModel(
                inputSourceRepository = inputResolver,
                checkpointRepository = checkpointStore,
                nativeImageProcessingRepository = imageStore,
                devicePowerMonitor = powerSource,
                defaultDispatcher = Dispatchers.Default,
                ioDispatcher = Dispatchers.IO
            )

            advanceUntilIdle()
            viewModel.startProcessing(
                imagePath = source,
                modelName = testModel().name,
                distributedMode = false
            )
            waitForTrue(pump = { advanceUntilIdle() }) { imageStore.processingEntered }

            viewModel.cancelProcessing()
            powerSource.setTier(DevicePowerTier.CRITICAL)
            assertTrue(cancelObservedLatch.await(2, java.util.concurrent.TimeUnit.SECONDS))
            waitForTrue(pump = { advanceUntilIdle() }) {
                imageStore.closeCalls.get() == 1 && !viewModel.isProcessingJobActive()
            }

            assertEquals(ProcessingStatus.CANCELED, viewModel.uiState.value.task?.status)
            assertFalse(viewModel.uiState.value.isProcessing)
            val savedCheckpoint = checkpointStore.loadCheckpoint()
            assertNotNull(savedCheckpoint)
            assertFalse(savedCheckpoint?.pausedThermal == true)
        }

    @Test
    fun localBatchCoolingIsCancellableAndPreservesCheckpoint() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputResolver = FakeInputSourceResolver().apply {
                register("content://source/cooling-cancel", listOf("content://images/t1.jpg", "content://images/t2.jpg"))
            }
            val checkpointStore = FakeCheckpointStore(null)
            val imageStore = FakeImageProcessingStore()
            val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.COOLING)
            val policy = LocalBatchPacingPolicy(conserveDelayMs = 1_500L, coolingMaxWaitMs = 15_000L)

            val viewModel = makeViewModel(
                inputSourceRepository = inputResolver,
                checkpointRepository = checkpointStore,
                nativeImageProcessingRepository = imageStore,
                devicePowerMonitor = powerSource,
                localBatchPacingPolicy = policy
            )

            viewModel.startProcessing(
                imagePath = "content://source/cooling-cancel",
                modelName = testModel().name,
                distributedMode = false
            )
            runCurrent()

            assertEquals(LocalItemPhase.COOLING_DOWN, viewModel.uiState.value.task?.localPhase)
            assertEquals(listOf("content://images/t1.jpg"), imageStore.processedUris)

            // User cancels while cooling: halts immediately, closes monitor, preserves checkpoint.
            viewModel.cancelProcessing()
            advanceUntilIdle()

            assertEquals(ProcessingStatus.CANCELED, viewModel.uiState.value.task?.status)
            assertFalse(viewModel.uiState.value.isProcessing)
            assertEquals(listOf("content://images/t1.jpg"), imageStore.processedUris)
            assertEquals(1, powerSource.closeCount)
            val savedCheckpoint = checkpointStore.loadCheckpoint()
            assertNotNull(savedCheckpoint)
            assertEquals(1, savedCheckpoint?.completedItems)
            assertEquals(listOf("content://images/t2.jpg"), savedCheckpoint?.pendingItems?.map { it.uri })
        }

    @Test
    fun localBatchCriticalThermalSavesCheckpointAndStopsCleanlyForResume() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputResolver = FakeInputSourceResolver().apply {
                register(
                    "content://source/critical",
                    listOf("content://images/k1.jpg", "content://images/k2.jpg", "content://images/k3.jpg")
                )
            }
            val checkpointStore = FakeCheckpointStore(null)
            val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.NORMAL)
            val imageStore = FakeImageProcessingStore().apply {
                // Escalate to CRITICAL after the first image finishes.
                onPrefetch = {
                    powerSource.setTier(DevicePowerTier.CRITICAL)
                }
            }

            val viewModel = makeViewModel(
                inputSourceRepository = inputResolver,
                checkpointRepository = checkpointStore,
                nativeImageProcessingRepository = imageStore,
                devicePowerMonitor = powerSource
            )

            viewModel.startProcessing(
                imagePath = "content://source/critical",
                modelName = testModel().name,
                distributedMode = false
            )
            advanceUntilIdle()

            // Only first image processed; batch stopped cleanly as PAUSED_THERMAL with outcome and checkpoint preserved.
            assertEquals(listOf("content://images/k1.jpg"), imageStore.processedUris)
            assertEquals(ProcessingStatus.PAUSED_THERMAL, viewModel.uiState.value.task?.status)
            assertFalse(viewModel.uiState.value.isProcessing)
            assertEquals(1, viewModel.uiState.value.task?.completedItems)
            assertEquals(2, viewModel.uiState.value.task?.pendingItems)
            assertEquals(1, powerSource.closeCount)

            val outcome = viewModel.uiState.value.lastRunOutcome
            assertNotNull(outcome)
            assertEquals(ProcessingStatus.PAUSED_THERMAL, outcome?.status)
            assertEquals(1, outcome?.completedItems)
            assertEquals(3, outcome?.totalItems)
            assertEquals(2, outcome?.pendingItems)
            assertEquals(0, outcome?.failedItems)

            val savedCheckpoint = checkpointStore.loadCheckpoint()
            assertNotNull(savedCheckpoint)
            assertTrue(savedCheckpoint?.pausedThermal == true)
            assertEquals(1, savedCheckpoint?.completedItems)
            assertEquals(
                listOf("content://images/k2.jpg", "content://images/k3.jpg"),
                savedCheckpoint?.pendingItems?.map { it.uri }
            )
        }

    @Test
    fun localBatchCoolingClosesSessionReleasesGpuOffMainThreadAndReopensOnResume() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputResolver = FakeInputSourceResolver().apply {
                register("content://source/cooling-gpu", listOf("content://images/g1.jpg", "content://images/g2.jpg"))
            }
            val events = mutableListOf<String>()
            val imageStore = FakeImageProcessingStore().apply {
                onOpenSession = { events += "open" }
                onCloseSession = { events += "close" }
            }
            val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.COOLING)
            val policy = LocalBatchPacingPolicy(conserveDelayMs = 1_500L, coolingMaxWaitMs = 15_000L)
            val releaseGpuCalls = java.util.concurrent.atomic.AtomicInteger(0)
            val scheduler = GpuIdleReleaseScheduler(
                scope = backgroundScope,
                ioDispatcher = mainDispatcherRule.testDispatcher,
                idleTimeoutMs = 45_000L,
                isLocalEngineInitialized = { true },
                releaseNativeGpuMemory = {
                    events += "release_gpu"
                    releaseGpuCalls.incrementAndGet()
                    true
                }
            )

            val viewModel = makeViewModel(
                inputSourceRepository = inputResolver,
                nativeImageProcessingRepository = imageStore,
                devicePowerMonitor = powerSource,
                localBatchPacingPolicy = policy,
                gpuIdleReleaseScheduler = scheduler
            )

            viewModel.startProcessing(
                imagePath = "content://source/cooling-gpu",
                modelName = testModel().name,
                distributedMode = false
            )
            runCurrent()

            // Entering COOLING_DOWN must close the active session before releasing GPU memory.
            assertEquals(LocalItemPhase.COOLING_DOWN, viewModel.uiState.value.task?.localPhase)
            assertEquals(listOf("content://images/g1.jpg"), imageStore.processedUris)
            assertEquals(1, imageStore.openedModelNames.size)
            assertEquals(1, imageStore.closeCalls.get())
            assertEquals(1, releaseGpuCalls.get())
            assertEquals(listOf("open", "close", "release_gpu"), events)

            // Cooling ends -> next local item lazily reopens the session and finishes cleanly.
            advanceTimeBy(2_000L)
            powerSource.setTier(DevicePowerTier.NORMAL)
            advanceUntilIdle()

            assertEquals(listOf("content://images/g1.jpg", "content://images/g2.jpg"), imageStore.processedUris)
            assertEquals(2, imageStore.openedModelNames.size)
            assertEquals(2, imageStore.closeCalls.get())
            assertEquals(1, releaseGpuCalls.get())
            assertEquals(listOf("open", "close", "release_gpu", "open", "close"), events)
            assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
        }

    @Test
    fun localBatchConserveKeepsSessionOpenWithoutReleasingGpu() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputResolver = FakeInputSourceResolver().apply {
                register("content://source/conserve-gpu", listOf("content://images/s1.jpg", "content://images/s2.jpg"))
            }
            val imageStore = FakeImageProcessingStore()
            val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.CONSERVE)
            val policy = LocalBatchPacingPolicy(conserveDelayMs = 1_500L, coolingMaxWaitMs = 15_000L)
            val releaseGpuCalls = java.util.concurrent.atomic.AtomicInteger(0)
            val scheduler = GpuIdleReleaseScheduler(
                scope = backgroundScope,
                ioDispatcher = mainDispatcherRule.testDispatcher,
                idleTimeoutMs = 45_000L,
                isLocalEngineInitialized = { true },
                releaseNativeGpuMemory = {
                    releaseGpuCalls.incrementAndGet()
                    true
                }
            )

            val viewModel = makeViewModel(
                inputSourceRepository = inputResolver,
                nativeImageProcessingRepository = imageStore,
                devicePowerMonitor = powerSource,
                localBatchPacingPolicy = policy,
                gpuIdleReleaseScheduler = scheduler
            )

            viewModel.startProcessing(
                imagePath = "content://source/conserve-gpu",
                modelName = testModel().name,
                distributedMode = false
            )
            runCurrent()

            // During short CONSERVE delay, session stays open and GPU is not released.
            assertEquals(listOf("content://images/s1.jpg"), imageStore.processedUris)
            assertEquals(1, imageStore.openedModelNames.size)
            assertEquals(0, imageStore.closeCalls.get())
            assertEquals(0, releaseGpuCalls.get())

            advanceTimeBy(1_500L)
            advanceUntilIdle()

            assertEquals(listOf("content://images/s1.jpg", "content://images/s2.jpg"), imageStore.processedUris)
            assertEquals(1, imageStore.openedModelNames.size)
            assertEquals(1, imageStore.closeCalls.get())
            assertEquals(0, releaseGpuCalls.get())
            assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
        }

    @Test
    fun localBatchCoolingEscalatingToCriticalSkipsReopenAndPausesCleanly() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputResolver = FakeInputSourceResolver().apply {
                register("content://source/cooling-critical", listOf("content://images/e1.jpg", "content://images/e2.jpg"))
            }
            val imageStore = FakeImageProcessingStore()
            val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.COOLING)
            val policy = LocalBatchPacingPolicy(conserveDelayMs = 1_500L, coolingMaxWaitMs = 15_000L)
            val releaseGpuCalls = java.util.concurrent.atomic.AtomicInteger(0)
            val scheduler = GpuIdleReleaseScheduler(
                scope = backgroundScope,
                ioDispatcher = mainDispatcherRule.testDispatcher,
                idleTimeoutMs = 45_000L,
                isLocalEngineInitialized = { true },
                releaseNativeGpuMemory = {
                    releaseGpuCalls.incrementAndGet()
                    true
                }
            )

            val viewModel = makeViewModel(
                inputSourceRepository = inputResolver,
                nativeImageProcessingRepository = imageStore,
                devicePowerMonitor = powerSource,
                localBatchPacingPolicy = policy,
                gpuIdleReleaseScheduler = scheduler
            )

            viewModel.startProcessing(
                imagePath = "content://source/cooling-critical",
                modelName = testModel().name,
                distributedMode = false
            )
            runCurrent()

            assertEquals(LocalItemPhase.COOLING_DOWN, viewModel.uiState.value.task?.localPhase)
            assertEquals(1, imageStore.closeCalls.get())
            assertEquals(1, releaseGpuCalls.get())

            // Thermal escalates to CRITICAL while cooling: pause without reopening session.
            powerSource.setTier(DevicePowerTier.CRITICAL)
            advanceUntilIdle()

            assertEquals(listOf("content://images/e1.jpg"), imageStore.processedUris)
            assertEquals(1, imageStore.openedModelNames.size)
            assertEquals(1, imageStore.closeCalls.get())
            assertEquals(ProcessingStatus.PAUSED_THERMAL, viewModel.uiState.value.task?.status)
            assertFalse(viewModel.uiState.value.isProcessing)
        }

    @Test
    fun localBatchCoolingReopenFailureReportsTerminalFailureAndPreservesCommittedOutputs() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputResolver = FakeInputSourceResolver().apply {
                register("content://source/cooling-reopen-fail", listOf("content://images/r1.jpg", "content://images/r2.jpg"))
            }
            val imageStore = FakeImageProcessingStore().apply {
                failOpenOnAttempt = 2
            }
            val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.COOLING)
            val policy = LocalBatchPacingPolicy(conserveDelayMs = 1_500L, coolingMaxWaitMs = 15_000L)

            val viewModel = makeViewModel(
                inputSourceRepository = inputResolver,
                nativeImageProcessingRepository = imageStore,
                devicePowerMonitor = powerSource,
                localBatchPacingPolicy = policy,
                stringProvider = StringProvider { _, args -> "open-failed:${args.firstOrNull()}" }
            )

            viewModel.startProcessing(
                imagePath = "content://source/cooling-reopen-fail",
                modelName = testModel().name,
                distributedMode = false
            )
            runCurrent()
            assertEquals(LocalItemPhase.COOLING_DOWN, viewModel.uiState.value.task?.localPhase)

            powerSource.setTier(DevicePowerTier.NORMAL)
            advanceUntilIdle()

            assertEquals(listOf("content://images/r1.jpg"), imageStore.processedUris)
            assertEquals(2, imageStore.openedModelNames.size)
            assertEquals(ProcessingStatus.FAILED, viewModel.uiState.value.task?.status)
            assertFalse(viewModel.uiState.value.isProcessing)
            assertEquals("open-failed:${testModel().name}", viewModel.uiState.value.task?.lastErrorMessage)
            assertEquals(1, viewModel.uiState.value.lastRunOutcome?.completedItems)
            assertEquals(1, viewModel.uiState.value.lastRunOutcome?.outputUris?.size)
        }

    @Test
    fun localBatchCriticalThermalBeforeStartSkipsOpenSessionAndUpdatesOutcome() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputResolver = FakeInputSourceResolver().apply {
                register(
                    "content://source/critical-prestart",
                    listOf("content://images/p1.jpg", "content://images/p2.jpg")
                )
            }
            val checkpointStore = FakeCheckpointStore(null)
            val imageStore = FakeImageProcessingStore()
            val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.CRITICAL)
            val coordinator = ProcessingForegroundCoordinator(RuntimeEnvironment.getApplication())
            val completions = mutableListOf<io.upix.service.ForegroundCompletionSnapshot>()
            val collectorJob = backgroundScope.launch {
                coordinator.completions.collect { completions += it }
            }

            val viewModel = makeViewModel(
                inputSourceRepository = inputResolver,
                checkpointRepository = checkpointStore,
                nativeImageProcessingRepository = imageStore,
                foregroundCoordinator = coordinator,
                devicePowerMonitor = powerSource
            )

            viewModel.startProcessing(
                imagePath = "content://source/critical-prestart",
                modelName = testModel().name,
                distributedMode = false
            )
            advanceUntilIdle()
            collectorJob.cancel()

            assertTrue("Native session must not be opened when CRITICAL before start", imageStore.openedModelNames.isEmpty())
            assertTrue(imageStore.processedUris.isEmpty())
            assertEquals(ProcessingStatus.PAUSED_THERMAL, viewModel.uiState.value.task?.status)
            assertFalse(viewModel.uiState.value.isProcessing)
            assertEquals(0, viewModel.uiState.value.task?.completedItems)
            assertEquals(2, viewModel.uiState.value.task?.pendingItems)
            assertEquals(1, completions.size)
            assertTrue(completions.single().pausedThermal)
            assertFalse(completions.single().completed)
            assertFalse(completions.single().canceled)
            assertEquals(0, completions.single().completedItems)
            assertEquals(2, completions.single().totalItems)

            val outcome = viewModel.uiState.value.lastRunOutcome
            assertNotNull(outcome)
            assertEquals(ProcessingStatus.PAUSED_THERMAL, outcome?.status)
            assertEquals(0, outcome?.completedItems)
            assertEquals(2, outcome?.totalItems)
            assertEquals(2, outcome?.pendingItems)

            val savedCheckpoint = checkpointStore.loadCheckpoint()
            assertNotNull(savedCheckpoint)
            assertTrue(savedCheckpoint?.pausedThermal == true)
            assertEquals(
                listOf("content://images/p1.jpg", "content://images/p2.jpg"),
                savedCheckpoint?.pendingItems?.map { it.uri }
            )
        }

    @Test
    fun localBatchConserveEscalatingToCriticalLogsWarningAndPausesThermal() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputResolver = FakeInputSourceResolver().apply {
                register(
                    "content://source/conserve-critical",
                    listOf("content://images/c1.jpg", "content://images/c2.jpg")
                )
            }
            val checkpointStore = FakeCheckpointStore(null)
            val imageStore = FakeImageProcessingStore()
            val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.CONSERVE)
            val logRepository = LogRepository()
            val policy = LocalBatchPacingPolicy(conserveDelayMs = 1_500L, coolingMaxWaitMs = 15_000L)

            val viewModel = makeViewModel(
                logRepository = logRepository,
                inputSourceRepository = inputResolver,
                checkpointRepository = checkpointStore,
                nativeImageProcessingRepository = imageStore,
                devicePowerMonitor = powerSource,
                localBatchPacingPolicy = policy
            )

            viewModel.startProcessing(
                imagePath = "content://source/conserve-critical",
                modelName = testModel().name,
                distributedMode = false
            )
            runCurrent()

            assertEquals(listOf("content://images/c1.jpg"), imageStore.processedUris)
            powerSource.setTier(DevicePowerTier.CRITICAL)
            advanceTimeBy(1_500L)
            advanceUntilIdle()

            assertEquals(ProcessingStatus.PAUSED_THERMAL, viewModel.uiState.value.task?.status)
            assertEquals(listOf("content://images/c1.jpg"), imageStore.processedUris)
            assertTrue(
                "Expected warning log when CONSERVE escalates to CRITICAL",
                logRepository.logs.value.any { entry ->
                    entry.level == io.upix.data.model.LogLevel.WARNING &&
                        entry.message.contains("CONSERVE", ignoreCase = true) &&
                        entry.message.contains("CRITICAL")
                }
            )
        }

    @Test
    fun queuedLocalBatchPausingOnCriticalThermalResetsToPendingHaltsQueueAndDoesNotLoop() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputResolver = FakeInputSourceResolver().apply {
                register(
                    "content://source/queued-critical-1",
                    listOf("content://images/q1.jpg", "content://images/q2.jpg")
                )
                register(
                    "content://source/queued-critical-2",
                    listOf("content://images/q3.jpg")
                )
            }
            val checkpointStore = FakeCheckpointStore(null)
            val powerSource = FakeDevicePowerSource(initialTier = DevicePowerTier.CRITICAL)
            val imageStore = FakeImageProcessingStore()

            val viewModel = makeViewModel(
                inputSourceRepository = inputResolver,
                checkpointRepository = checkpointStore,
                nativeImageProcessingRepository = imageStore,
                devicePowerMonitor = powerSource
            )

            val batch1 = viewModel.enqueueBatch(
                imagePath = "content://source/queued-critical-1",
                modelName = testModel().name,
                distributedMode = false,
                outputDirectoryUri = null
            )
            val batch2 = viewModel.enqueueBatch(
                imagePath = "content://source/queued-critical-2",
                modelName = testModel().name,
                distributedMode = false,
                outputDirectoryUri = null
            )
            assertNotNull(batch1)
            assertNotNull(batch2)

            viewModel.startBatchQueue()
            advanceUntilIdle()

            assertTrue("Must not open native session when CRITICAL", imageStore.openedModelNames.isEmpty())
            assertFalse("Queue must halt automatically on thermal pause", viewModel.uiState.value.isQueueRunning)
            assertFalse(viewModel.uiState.value.isProcessing)
            assertEquals(ProcessingStatus.PAUSED_THERMAL, viewModel.uiState.value.task?.status)
            assertEquals(
                PersistedQueueItemStatus.PENDING,
                viewModel.uiState.value.queueItems.first { it.id == batch1 }.status
            )
            assertEquals(
                PersistedQueueItemStatus.PENDING,
                viewModel.uiState.value.queueItems.first { it.id == batch2 }.status
            )
            assertEquals(batch1, viewModel.uiState.value.lastRunOutcome?.batchId)
            assertEquals(ProcessingStatus.PAUSED_THERMAL, viewModel.uiState.value.lastRunOutcome?.status)

            // Once cooled down, user manually resuming the queue completes both batches.
            powerSource.setTier(DevicePowerTier.NORMAL)
            viewModel.startBatchQueue()
            advanceUntilIdle()

            assertEquals(
                listOf("content://images/q1.jpg", "content://images/q2.jpg", "content://images/q3.jpg"),
                imageStore.processedUris
            )
            assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
        }

    private fun makeViewModel(
        logRepository: LogRepository = LogRepository(),
        modelRepository: ModelProvider = FakeModelProvider(testModel()),
        inputSourceRepository: InputSourceResolver = FakeInputSourceResolver(),
        batchOutputRepository: BatchOutputStore = FakeBatchOutputStore(),
        checkpointRepository: ProcessingCheckpointStore = FakeCheckpointStore(null),
        queueRepository: ProcessingQueueStore = FakeQueueStore(),
        nativeImageProcessingRepository: ImageProcessingStore = FakeImageProcessingStore(),
        foregroundCoordinator: ProcessingForegroundCoordinator? = null,
        devicePowerMonitor: DevicePowerSource? = null,
        localBatchPacingPolicy: LocalBatchPacingPolicy = LocalBatchPacingPolicy(),
        gpuIdleReleaseScheduler: GpuIdleReleaseScheduler? = null,
        ioDispatcher: CoroutineDispatcher = mainDispatcherRule.testDispatcher,
        defaultDispatcher: CoroutineDispatcher = mainDispatcherRule.testDispatcher,
        stringProvider: StringProvider = StringProvider { _, _ -> "" }
    ): ProcessingViewModel = ProcessingViewModel(
        logRepository = logRepository,
        modelRepository = modelRepository,
        inputSourceRepository = inputSourceRepository,
        batchOutputRepository = batchOutputRepository,
        checkpointRepository = checkpointRepository,
        queueRepository = queueRepository,
        nativeImageProcessingRepository = nativeImageProcessingRepository,
        foregroundCoordinator = foregroundCoordinator,
        devicePowerMonitor = devicePowerMonitor,
        localBatchPacingPolicy = localBatchPacingPolicy,
        gpuIdleReleaseScheduler = gpuIdleReleaseScheduler,
        ioDispatcher = ioDispatcher,
        defaultDispatcher = defaultDispatcher,
        stringProvider = stringProvider,
        // 默认不跳过：单测不携带真实标记字节，探测恒为 null。
        probeSrMarker = { null }
    )

    private class FakeDevicePowerSource(
        initialTier: DevicePowerTier = DevicePowerTier.NORMAL
    ) : DevicePowerSource {
        private val _powerTier = MutableStateFlow(initialTier)
        override val powerTier: StateFlow<DevicePowerTier> = _powerTier.asStateFlow()
        var startCount: Int = 0
            private set
        var closeCount: Int = 0
            private set
        var sampleCount: Int = 0
            private set
        var onSampleBetweenItems: ((Int) -> DevicePowerTier?)? = null

        fun setTier(tier: DevicePowerTier) {
            _powerTier.value = tier
        }

        override fun startMonitoring(): AutoCloseable {
            startCount += 1
            return AutoCloseable {
                closeCount += 1
            }
        }

        override fun sampleBetweenItems(): DevicePowerTier {
            sampleCount += 1
            val updated = onSampleBetweenItems?.invoke(sampleCount)
            if (updated != null) {
                _powerTier.value = updated
            }
            return _powerTier.value
        }
    }

    private class FakeModelProvider(
        private vararg val modelInfos: ModelInfo
    ) : ModelProvider {
        private val _models = MutableStateFlow(modelInfos.toList())
        override val models: StateFlow<List<ModelInfo>> = _models.asStateFlow()

        override fun getModelByName(name: String): ModelInfo? {
            return modelInfos.firstOrNull { it.name == name }
        }

        override fun modelDirectoryPath(): String = "/models"

        override suspend fun refreshModels() {
            _models.value = modelInfos.toList()
        }

        override suspend fun importModels(inputUris: List<Uri>): ModelImportResult =
            ModelImportResult()

        override suspend fun deleteModel(modelInfo: ModelInfo) {
            _models.value = _models.value.filterNot { it.name == modelInfo.name }
        }
    }

    private class FakeInputSourceResolver : InputSourceResolver {
        private val sourceMap = mutableMapOf<String, List<ResolvedImageInput>>()
        var resolveCallCount: Int = 0
            private set
        var enumerateCallCount: Int = 0
            private set

        fun register(source: String, uris: List<String>) {
            sourceMap[source] = uris.map { uri ->
                ResolvedImageInput(
                    uri = android.net.Uri.parse(uri),
                    displayName = uri.substringAfterLast('/', uri)
                )
            }
        }

        override fun resolveImageInputs(
            source: String,
            nested: Boolean
        ): List<ResolvedImageInput> {
            resolveCallCount += 1
            return sourceMap[source].orEmpty()
        }

        override fun enumerateImageInputs(
            source: String,
            nested: Boolean
        ): List<ResolvedImageInput> {
            enumerateCallCount += 1
            return sourceMap[source].orEmpty()
        }

        fun resetCallCount() {
            resolveCallCount = 0
            enumerateCallCount = 0
        }
    }

    private class FakeBatchOutputStore(
        private val hasBackupForUris: Set<String> = emptySet()
    ) : BatchOutputStore {
        private val outputRoot = File("build/test-outputs/viewmodel").also { root ->
            if (!root.exists()) {
                root.mkdirs()
            }
        }

        override fun prepareOutputDirectory(
            source: String,
            modelName: String,
            preferredTreeUri: String?,
            overwriteOriginal: Boolean,
            backupOriginal: Boolean,
            processNestedFolders: Boolean,
            resumeOutputDirectory: String?,
            resumeOutputDirectoryUri: String?,
            resumeOverwriteOriginal: Boolean?,
            resumeBackupOriginal: Boolean?
        ): BatchOutputDirectory {
            val outputDir = File(outputRoot, "batch").also { dir ->
                if (!dir.exists()) {
                    dir.mkdirs()
                }
            }
            return BatchOutputDirectory(
                batchId = "batch",
                displayPath = outputDir.absolutePath,
                outputDirectoryUri = null,
                internalDirectory = outputDir,
                overwriteOriginal = overwriteOriginal,
                backupOriginal = backupOriginal
            )
        }

        override fun outputFileFor(
            outputDirectory: BatchOutputDirectory,
            input: ResolvedImageInput
        ): File {
            val safeName = input.displayName.ifBlank { "image" }.replace(Regex("[^A-Za-z0-9._-]"), "_")
            val outputDir = requireNotNull(outputDirectory.internalDirectory)
            return File(outputDir, "$safeName.png")
        }

        override fun isOutputReady(
            outputDirectory: BatchOutputDirectory,
            input: ResolvedImageInput
        ): Boolean {
            return false
        }

        override fun firstReadyOutputUri(
            outputDirectory: BatchOutputDirectory,
            inputs: List<ResolvedImageInput>
        ): String? = inputs.firstOrNull()?.let { "content://outputs/${it.displayName}" }

        override fun readyOutputUris(
            outputDirectory: BatchOutputDirectory,
            inputs: List<ResolvedImageInput>
        ): List<String> = inputs.map { "content://outputs/${it.displayName}" }

        override fun hasBackup(input: ResolvedImageInput): Boolean =
            input.uri.toString() in hasBackupForUris

        override fun restoreBackup(input: ResolvedImageInput): Result<Unit> = Result.success(Unit)

        override fun commitOutput(
            outputDirectory: BatchOutputDirectory,
            input: ResolvedImageInput,
            outputFile: File
        ): Result<String> {
            if (!outputFile.exists()) {
                outputFile.parentFile?.mkdirs()
                outputFile.writeBytes(byteArrayOf(0x01))
            }
            return Result.success(outputFile.absolutePath)
        }

        override fun discardOutputFile(outputFile: File) {
            if (outputFile.exists()) {
                outputFile.delete()
            }
        }
    }

    private class FakeCheckpointStore(
        checkpoint: ProcessingCheckpoint?
    ) : ProcessingCheckpointStore {
        private val state = MutableStateFlow(checkpoint)
        private val pendingDeltas = mutableListOf<ProcessingCheckpointDelta>()
        val persistedCheckpoints = mutableListOf<ProcessingCheckpoint>()
        val appendedDeltas = mutableListOf<ProcessingCheckpointDelta>()
        var clearCallCount: Int = 0
            private set

        override val checkpoint: StateFlow<ProcessingCheckpoint?>
            get() = state.asStateFlow()

        override suspend fun persistCheckpoint(checkpoint: ProcessingCheckpoint) {
            persistedCheckpoints += checkpoint
            pendingDeltas.clear()
            state.value = checkpoint
        }

        override suspend fun appendCheckpointDelta(delta: ProcessingCheckpointDelta) {
            appendedDeltas += delta
            pendingDeltas += delta
        }

        override suspend fun loadCheckpoint(): ProcessingCheckpoint? {
            val base = state.value ?: return null
            if (pendingDeltas.isEmpty()) {
                return base
            }
            val merged = ProcessingCheckpointRepository.applyDeltas(base, pendingDeltas)
            state.value = merged
            return merged
        }

        override suspend fun clearCheckpoint() {
            clearCallCount += 1
            pendingDeltas.clear()
            state.value = null
        }
    }

    private class FakeQueueStore(
        initialSnapshot: ProcessingQueueSnapshot = ProcessingQueueSnapshot()
    ) : ProcessingQueueStore {
        private val state = MutableStateFlow(initialSnapshot)
        val persistCallCount = java.util.concurrent.atomic.AtomicInteger(0)

        override val queue: StateFlow<ProcessingQueueSnapshot>
            get() = state.asStateFlow()

        override suspend fun persistQueue(snapshot: ProcessingQueueSnapshot) {
            persistCallCount.incrementAndGet()
            state.value = snapshot
        }

        override fun loadQueue(): ProcessingQueueSnapshot {
            return state.value
        }
    }

    private class FakeImageProcessingStore : ImageProcessingStore {
        val processedUris = mutableListOf<String>()
        val openedModelNames = mutableListOf<String>()
        val openedQualityFlags = mutableListOf<Pair<Boolean, Boolean>>()
        val failingUris = mutableSetOf<String>()
        private var qualitySettings = QualityEnhancementSettings()

        // 取消测试用：处理阻塞在闩上制造可取消的“运行中”窗口。
        var processBlocker: (() -> Unit)? = null
        var processBlockerForUri: ((String) -> Unit)? = null
        var onProcessStart: ((ResolvedImageInput, File) -> Unit)? = null
        var returnCancellationOnCancel: Boolean = false
        var onOpenSession: (() -> Unit)? = null
        var onCloseSession: (() -> Unit)? = null
        var onSessionCancel: (() -> Unit)? = null
        var onPrefetch: ((ResolvedImageInput) -> Unit)? = null
        var failOpenOnAttempt: Int? = null
        val progressEventsByUri = mutableMapOf<String, List<Triple<Int, Int, Int>>>()
        var onAfterProgressEvent: (() -> Unit)? = null
        val cancelCalls = java.util.concurrent.atomic.AtomicInteger(0)
        val closeCalls = java.util.concurrent.atomic.AtomicInteger(0)

        @Volatile
        var processingEntered = false
            private set

        override fun updateQualityEnhancementSettings(settings: QualityEnhancementSettings) {
            qualitySettings = settings
        }

        override fun currentQualityEnhancementSettings(): QualityEnhancementSettings = qualitySettings

        override fun openSession(
            modelName: String,
            modelBasePath: String,
            preferGpu: Boolean
        ): ImageProcessingSession? = openSession(
            modelName = modelName,
            modelBasePath = modelBasePath,
            preferGpu = preferGpu,
            ttaMode = false,
            doubleUpscale = false
        )

        override fun openSession(
            modelName: String,
            modelBasePath: String,
            preferGpu: Boolean,
            ttaMode: Boolean,
            doubleUpscale: Boolean
        ): ImageProcessingSession? {
            openedModelNames += modelName
            openedQualityFlags += Pair(ttaMode, doubleUpscale)
            onOpenSession?.invoke()
            if (failOpenOnAttempt != null && openedModelNames.size == failOpenOnAttempt) {
                return null
            }
            return object : ImageProcessingSession {
                @Volatile
                private var cancelRequested = false

                override fun process(
                    input: ResolvedImageInput,
                    outputFile: File
                ): Result<NativeProcessResult> = process(input, outputFile, null)

                override fun process(
                    input: ResolvedImageInput,
                    outputFile: File,
                    onProgress: ((stage: Int, percent: Int, etaSeconds: Int) -> Unit)?
                ): Result<NativeProcessResult> {
                    val uri = input.uri.toString()
                    processingEntered = true
                    onProcessStart?.invoke(input, outputFile)
                    processBlocker?.invoke()
                    processBlockerForUri?.invoke(uri)
                    if (returnCancellationOnCancel && cancelRequested) {
                        return Result.failure(kotlinx.coroutines.CancellationException("Local processing canceled"))
                    }
                    progressEventsByUri[uri]?.forEach { (stage, percent, eta) ->
                        onProgress?.invoke(stage, percent, eta)
                        onAfterProgressEvent?.invoke()
                    }
                    processedUris += uri
                    if (uri in failingUris) {
                        return Result.failure(IllegalStateException("mock failure for $uri"))
                    }
                    outputFile.parentFile?.mkdirs()
                    outputFile.writeBytes(byteArrayOf(0x02))
                    return Result.success(
                        NativeProcessResult(
                            outputFile = outputFile,
                            inputWidth = 10,
                            inputHeight = 10,
                            outputWidth = 20,
                            outputHeight = 20
                        )
                    )
                }

                override fun prefetch(input: ResolvedImageInput) {
                    onPrefetch?.invoke(input)
                }

                override fun cancel() {
                    cancelRequested = true
                    cancelCalls.incrementAndGet()
                    onSessionCancel?.invoke()
                }

                override fun close() {
                    closeCalls.incrementAndGet()
                    onCloseSession?.invoke()
                }
            }
        }
    }

}
