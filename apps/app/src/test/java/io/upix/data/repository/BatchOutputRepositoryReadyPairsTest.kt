package io.upix.data.repository

import android.net.Uri
import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotEquals
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@RunWith(RobolectricTestRunner::class)
class BatchOutputRepositoryReadyPairsTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun readyOutputPairs_collectsAllReadyInternalPairsInOrder() {
        val context = RuntimeEnvironment.getApplication()
        val repository = BatchOutputRepository(context)
        val inputDir = tempFolder.newFolder("inputs")
        val outputDir = tempFolder.newFolder("outputs")

        val inputs = listOf("img1.png", "img2.png", "img3.png", "img4.png").map { name ->
            val file = File(inputDir, name).apply { writeBytes(byteArrayOf(1, 2, 3)) }
            ResolvedImageInput(
                uri = Uri.fromFile(file),
                displayName = name
            )
        }
        val outputDirectory = BatchOutputDirectory(
            batchId = "batch-4",
            displayPath = outputDir.absolutePath,
            outputDirectoryUri = null,
            internalDirectory = outputDir,
            overwriteOriginal = false,
            backupOriginal = false
        )

        // Create outputs for items 1, 2, and 4 (omit item 3 to verify missing items are skipped).
        val expectedPairs = listOf(inputs[0], inputs[1], inputs[3]).map { input ->
            val tempOutput = repository.outputFileFor(outputDirectory, input)
            val finalFile = File(outputDir, tempOutput.name).apply { writeBytes(byteArrayOf(4, 5, 6)) }
            ReadyOutputPair(
                inputUri = input.uri.toString(),
                outputUri = Uri.fromFile(finalFile).toString()
            )
        }

        val actualPairs = repository.readyOutputPairs(outputDirectory, inputs)
        assertEquals(expectedPairs, actualPairs)
        assertEquals(expectedPairs.map { it.outputUri }, repository.readyOutputUris(outputDirectory, inputs))
    }

    @Test
    fun readyOutputPairs_overwriteOriginalUsesReadableBackupAndSkipsMissingBackups() {
        val context = RuntimeEnvironment.getApplication()
        val repository = BatchOutputRepository(context)
        val sourceDir = tempFolder.newFolder("overwrite_sources")
        val backupDir = File(sourceDir, ".bak").apply { mkdirs() }

        val firstFile = File(sourceDir, "first.png").apply { writeBytes(byteArrayOf(1)) }
        val secondFile = File(sourceDir, "second.png").apply { writeBytes(byteArrayOf(2)) }
        val firstBackup = File(backupDir, "first.png").apply { writeBytes(byteArrayOf(9)) }

        val inputs = listOf(
            ResolvedImageInput(uri = Uri.fromFile(firstFile), displayName = "first.png"),
            ResolvedImageInput(uri = Uri.fromFile(secondFile), displayName = "second.png")
        )
        val outputDirectory = BatchOutputDirectory(
            batchId = "batch-overwrite",
            displayPath = sourceDir.absolutePath,
            outputDirectoryUri = null,
            internalDirectory = sourceDir,
            overwriteOriginal = true,
            backupOriginal = true
        )

        val pairs = repository.readyOutputPairs(outputDirectory, inputs)
        assertEquals(1, pairs.size)
        assertEquals(Uri.fromFile(firstBackup).toString(), pairs[0].inputUri)
        assertEquals(Uri.fromFile(firstFile).toString(), pairs[0].outputUri)
        assertNotEquals(pairs[0].inputUri, pairs[0].outputUri)
    }
}
