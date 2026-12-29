package io.upix.data.repository

import android.net.Uri
import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@RunWith(RobolectricTestRunner::class)
class BatchOutputRepositoryGifTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun followGifInputResolvesPngLocallyAndGifRemotely() {
        val context = RuntimeEnvironment.getApplication()
        val repository = BatchOutputRepository(context)
        val inputDir = tempFolder.newFolder("gif_inputs")
        val outputDir = tempFolder.newFolder("gif_outputs")
        val gifFile = File(inputDir, "crane_loop.gif").apply { writeBytes(byteArrayOf(0x47, 0x49, 0x46)) }
        val input = ResolvedImageInput(uri = Uri.fromFile(gifFile), displayName = "crane_loop.gif")
        val outputDirectory = BatchOutputDirectory(
            batchId = "batch-gif",
            displayPath = outputDir.absolutePath,
            outputDirectoryUri = null,
            internalDirectory = outputDir,
            overwriteOriginal = false,
            backupOriginal = false
        )

        repository.requestedOutputFormat = OutputImageFormat.FOLLOW
        repository.setWriteGif(false)
        val localOutput = repository.outputFileFor(outputDirectory, input)
        assertEquals("crane_loop.png", localOutput.name)
        assertEquals("png", outputFormatFor(localOutput))

        repository.setWriteGif(true)
        val remoteOutput = repository.outputFileFor(outputDirectory, input)
        assertEquals("crane_loop.gif", remoteOutput.name)
        assertEquals("gif", outputFormatFor(remoteOutput))
    }

    @Test
    fun explicitGifFormatNamesOutputGifAndMapsImageGifMimeType() {
        val context = RuntimeEnvironment.getApplication()
        val repository = BatchOutputRepository(context)
        val inputDir = tempFolder.newFolder("webp_inputs")
        val outputDir = tempFolder.newFolder("webp_outputs")
        val webpFile = File(inputDir, "anim.webp").apply { writeBytes(byteArrayOf(0x52, 0x49, 0x46, 0x46)) }
        val input = ResolvedImageInput(uri = Uri.fromFile(webpFile), displayName = "anim.webp")
        val outputDirectory = BatchOutputDirectory(
            batchId = "batch-gif-forced",
            displayPath = outputDir.absolutePath,
            outputDirectoryUri = null,
            internalDirectory = outputDir,
            overwriteOriginal = false,
            backupOriginal = false
        )

        repository.requestedOutputFormat = OutputImageFormat.GIF
        repository.setWriteGif(true)
        val output = repository.outputFileFor(outputDirectory, input)
        assertEquals("anim.gif", output.name)
        assertEquals("gif", outputFormatFor(output))
        assertEquals("image/gif", repository.mimeTypeForOutputName(output.name))
        assertEquals("image/gif", repository.mimeTypeForOutputName("LOOP.GIF"))
        assertEquals("image/png", repository.mimeTypeForOutputName("static.png"))
    }
}
