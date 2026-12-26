package io.upix.util

import android.content.Context
import android.content.Intent
import android.content.pm.ActivityInfo
import android.content.pm.PackageManager
import android.net.Uri
import androidx.core.content.IntentCompat
import io.upix.MainActivity
import io.upix.data.repository.LogRepository
import io.upix.data.repository.isImageMimeOrName
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.Shadows.shadowOf
import java.io.ByteArrayInputStream
import java.io.File

@RunWith(RobolectricTestRunner::class)
class ShareFlowTest {
    private lateinit var appContext: Context
    private lateinit var logRepository: LogRepository

    @Before
    fun setUp() {
        appContext = RuntimeEnvironment.getApplication()
        logRepository = LogRepository()
        clearFileProviderCache()
    }

    private fun clearFileProviderCache() {
        runCatching {
            val cacheField = androidx.core.content.FileProvider::class.java.getDeclaredField("sCache")
            cacheField.isAccessible = true
            (cacheField.get(null) as? MutableMap<*, *>)?.clear()
        }
    }

    @Test
    fun `extractSharedImageUris extracts single image from ACTION_SEND`() {
        val uri = Uri.parse("content://media/external/images/media/42")
        val intent = Intent(Intent.ACTION_SEND).apply {
            type = "image/jpeg"
            putExtra(Intent.EXTRA_STREAM, uri)
        }

        val extracted = extractSharedImageUris(intent, logRepository)

        assertEquals(listOf(uri), extracted)
    }

    @Test
    fun `extractSharedImageUris extracts multiple images from ACTION_SEND_MULTIPLE`() {
        val uri1 = Uri.parse("content://media/external/images/media/1")
        val uri2 = Uri.parse("content://media/external/images/media/2")
        val intent = Intent(Intent.ACTION_SEND_MULTIPLE).apply {
            type = "image/*"
            putParcelableArrayListExtra(Intent.EXTRA_STREAM, arrayListOf(uri1, uri2))
        }

        val extracted = extractSharedImageUris(intent, logRepository)

        assertEquals(listOf(uri1, uri2), extracted)
    }

    @Test
    fun `extractSharedImageUris ignores non-image MIME type and logs warning`() {
        val intent = Intent(Intent.ACTION_SEND).apply {
            type = "text/plain"
            putExtra(Intent.EXTRA_STREAM, Uri.parse("content://example/doc/1"))
        }

        val extracted = extractSharedImageUris(intent, logRepository)

        assertTrue(extracted.isEmpty())
        assertTrue(logRepository.logs.value.any { it.message.contains("unsupported MIME type") })
    }

    @Test
    fun `extractSharedImageUris ignores empty EXTRA_STREAM and logs warning`() {
        val intent = Intent(Intent.ACTION_SEND).apply {
            type = "image/png"
        }

        val extracted = extractSharedImageUris(intent, logRepository)

        assertTrue(extracted.isEmpty())
        assertTrue(logRepository.logs.value.any { it.message.contains("empty EXTRA_STREAM") })
    }

    @Test
    fun `extractSharedImageUris ignores intents launched from history`() {
        val uri = Uri.parse("content://media/external/images/media/99")
        val intent = Intent(Intent.ACTION_SEND).apply {
            type = "image/png"
            putExtra(Intent.EXTRA_STREAM, uri)
            addFlags(Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY)
        }

        val extracted = extractSharedImageUris(intent, logRepository)

        assertTrue(extracted.isEmpty())
    }

    @Test
    fun `markShareIntentConsumed prevents duplicate import on subsequent reads`() {
        val uri = Uri.parse("content://media/external/images/media/77")
        val intent = Intent(Intent.ACTION_SEND).apply {
            type = "image/png"
            putExtra(Intent.EXTRA_STREAM, uri)
        }

        assertEquals(listOf(uri), extractSharedImageUris(intent, logRepository))
        markShareIntentConsumed(intent)

        assertTrue(extractSharedImageUris(intent, logRepository).isEmpty())
        assertNull(IntentCompat.getParcelableExtra(intent, Intent.EXTRA_STREAM, Uri::class.java))
    }

    @Test
    fun `copyUriToIntakeCache copies stream to private cache with image extension`() {
        val uri = Uri.parse("content://com.example.chat.provider/attachments/12345")
        val payload = byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A)
        shadowOf(appContext.contentResolver).registerInputStream(uri, ByteArrayInputStream(payload))

        val cachedFile = copyUriToIntakeCache(appContext, uri, logRepository)

        assertNotNull(cachedFile)
        assertTrue(cachedFile!!.exists())
        assertTrue(cachedFile.absolutePath.startsWith(File(appContext.cacheDir, "shared_intake").absolutePath))
        assertTrue(isImageMimeOrName(mimeType = null, name = cachedFile.name))
        assertArrayEquals(payload, cachedFile.readBytes())
        cachedFile.delete()
    }

    @Test
    fun `copyUriToIntakeCache returns null and logs warning for unreadable URI`() {
        val uri = Uri.parse("content://com.example.missing.provider/item/missing")

        val cachedFile = copyUriToIntakeCache(appContext, uri, logRepository)

        assertNull(cachedFile)
        assertTrue(logRepository.logs.value.any { it.message.contains("Failed to cache shared image URI") })
    }

    @Test
    fun `buildShareImageChooserIntent builds ACTION_SEND chooser with ClipData and read grant`() {
        val shareUri = Uri.parse("content://io.upix.fileprovider/internal_output/upscaled.png")

        val chooserIntent = buildShareImageChooserIntent(appContext, shareUri)

        assertEquals(Intent.ACTION_CHOOSER, chooserIntent.action)
        assertTrue((chooserIntent.flags and Intent.FLAG_GRANT_READ_URI_PERMISSION) != 0)
        val innerIntent = IntentCompat.getParcelableExtra(chooserIntent, Intent.EXTRA_INTENT, Intent::class.java)
        assertNotNull(innerIntent)
        assertEquals(Intent.ACTION_SEND, innerIntent!!.action)
        assertEquals("image/*", innerIntent.type)
        assertEquals(shareUri, IntentCompat.getParcelableExtra(innerIntent, Intent.EXTRA_STREAM, Uri::class.java))
        assertNotNull(innerIntent.clipData)
        assertEquals(shareUri, innerIntent.clipData!!.getItemAt(0).uri)
        assertTrue((innerIntent.flags and Intent.FLAG_GRANT_READ_URI_PERMISSION) != 0)
    }

    @Test
    fun `shareImageOutput returns false and logs warning for missing file`() {
        val missingPath = File(appContext.filesDir, "Upix/does_not_exist.png").absolutePath

        val shared = shareImageOutput(appContext, missingPath, logRepository)

        assertFalse(shared)
        assertTrue(logRepository.logs.value.any { it.message.contains("Cannot resolve share output URI") })
    }

    @Test
    fun `shareImageOutput returns false for unmapped cacheDir path`() {
        val cacheFile = File(appContext.cacheDir, "shared_intake/private_only.png").apply {
            parentFile?.mkdirs()
            writeBytes(byteArrayOf(1, 2, 3, 4))
        }
        try {
            val shared = shareImageOutput(appContext, cacheFile.absolutePath, logRepository)
            assertFalse(shared)
        } finally {
            cacheFile.delete()
        }
    }

    @Test
    fun `shareImageOutput launches chooser for file inside mapped Upix output directory`() {
        val outputFile = File(appContext.filesDir, "Upix/result_test.png").apply {
            parentFile?.mkdirs()
            writeBytes(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47))
        }
        try {
            val shared = shareImageOutput(appContext, outputFile.absolutePath, logRepository)

            assertTrue(shared)
            val startedIntent = shadowOf(RuntimeEnvironment.getApplication()).nextStartedActivity
            assertNotNull(startedIntent)
            assertEquals(Intent.ACTION_CHOOSER, startedIntent.action)
            val innerIntent = IntentCompat.getParcelableExtra(startedIntent, Intent.EXTRA_INTENT, Intent::class.java)
            assertNotNull(innerIntent)
            assertEquals(Intent.ACTION_SEND, innerIntent!!.action)
            val streamUri = IntentCompat.getParcelableExtra(innerIntent, Intent.EXTRA_STREAM, Uri::class.java)
            assertNotNull(streamUri)
            assertEquals("content", streamUri!!.scheme)
            assertEquals("${appContext.packageName}.fileprovider", streamUri.authority)
        } finally {
            outputFile.delete()
        }
    }

    @Test
    fun `buildShareMultipleImagesChooserIntent builds ACTION_SEND_MULTIPLE with ClipData and read grant`() {
        val shareUris = listOf(
            Uri.parse("content://io.upix.fileprovider/internal_output/out_1.png"),
            Uri.parse("content://io.upix.fileprovider/internal_output/out_2.png"),
            Uri.parse("content://io.upix.fileprovider/internal_output/out_3.png")
        )

        val chooserIntent = buildShareMultipleImagesChooserIntent(appContext, shareUris)

        assertEquals(Intent.ACTION_CHOOSER, chooserIntent.action)
        assertTrue((chooserIntent.flags and Intent.FLAG_GRANT_READ_URI_PERMISSION) != 0)
        val innerIntent = IntentCompat.getParcelableExtra(chooserIntent, Intent.EXTRA_INTENT, Intent::class.java)
        assertNotNull(innerIntent)
        assertEquals(Intent.ACTION_SEND_MULTIPLE, innerIntent!!.action)
        assertEquals("image/*", innerIntent.type)
        val streams = IntentCompat.getParcelableArrayListExtra(innerIntent, Intent.EXTRA_STREAM, Uri::class.java)
        assertEquals(shareUris, streams)
        assertNotNull(innerIntent.clipData)
        assertEquals(3, innerIntent.clipData!!.itemCount)
        assertEquals(shareUris[0], innerIntent.clipData!!.getItemAt(0).uri)
        assertEquals(shareUris[1], innerIntent.clipData!!.getItemAt(1).uri)
        assertEquals(shareUris[2], innerIntent.clipData!!.getItemAt(2).uri)
        assertTrue((innerIntent.flags and Intent.FLAG_GRANT_READ_URI_PERMISSION) != 0)
    }

    @Test
    fun `buildShareMultipleImagesChooserIntent falls back to ACTION_SEND for single URI`() {
        val singleUri = Uri.parse("content://io.upix.fileprovider/internal_output/only_one.png")

        val chooserIntent = buildShareMultipleImagesChooserIntent(appContext, listOf(singleUri))

        val innerIntent = IntentCompat.getParcelableExtra(chooserIntent, Intent.EXTRA_INTENT, Intent::class.java)
        assertNotNull(innerIntent)
        assertEquals(Intent.ACTION_SEND, innerIntent!!.action)
        assertEquals(singleUri, IntentCompat.getParcelableExtra(innerIntent, Intent.EXTRA_STREAM, Uri::class.java))
    }

    @Test
    fun `shareImageOutputs skips missing files and shares remaining valid outputs via ACTION_SEND_MULTIPLE`() {
        val output1 = File(appContext.filesDir, "Upix/batch_share_1.png").apply {
            parentFile?.mkdirs()
            writeBytes(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47))
        }
        val output2 = File(appContext.filesDir, "Upix/batch_share_2.png").apply {
            parentFile?.mkdirs()
            writeBytes(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47))
        }
        val missingPath = File(appContext.filesDir, "Upix/batch_share_missing.png").absolutePath
        try {
            val shared = shareImageOutputs(
                context = appContext,
                rawOutputs = listOf(output1.absolutePath, missingPath, output2.absolutePath),
                logRepository = logRepository
            )

            assertTrue(shared)
            val startedIntent = shadowOf(RuntimeEnvironment.getApplication()).nextStartedActivity
            assertNotNull(startedIntent)
            assertEquals(Intent.ACTION_CHOOSER, startedIntent.action)
            val innerIntent = IntentCompat.getParcelableExtra(startedIntent, Intent.EXTRA_INTENT, Intent::class.java)
            assertNotNull(innerIntent)
            assertEquals(Intent.ACTION_SEND_MULTIPLE, innerIntent!!.action)
            val streams = IntentCompat.getParcelableArrayListExtra(innerIntent, Intent.EXTRA_STREAM, Uri::class.java)
            assertNotNull(streams)
            assertEquals(2, streams!!.size)
            assertTrue(streams.all { it.authority == "${appContext.packageName}.fileprovider" })
        } finally {
            output1.delete()
            output2.delete()
        }
    }

    @Test
    fun `shareImageOutputs falls back to ACTION_SEND when only one output resolves`() {
        val output1 = File(appContext.filesDir, "Upix/batch_single_valid.png").apply {
            parentFile?.mkdirs()
            writeBytes(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47))
        }
        val missingPath = File(appContext.filesDir, "Upix/batch_single_missing.png").absolutePath
        try {
            val shared = shareImageOutputs(
                context = appContext,
                rawOutputs = listOf(missingPath, output1.absolutePath),
                logRepository = logRepository
            )

            assertTrue(shared)
            val startedIntent = shadowOf(RuntimeEnvironment.getApplication()).nextStartedActivity
            assertNotNull(startedIntent)
            val innerIntent = IntentCompat.getParcelableExtra(startedIntent, Intent.EXTRA_INTENT, Intent::class.java)
            assertNotNull(innerIntent)
            assertEquals(Intent.ACTION_SEND, innerIntent!!.action)
        } finally {
            output1.delete()
        }
    }

    @Test
    fun `shareImageOutputs returns false when zero outputs resolve`() {
        val missing1 = File(appContext.filesDir, "Upix/none_1.png").absolutePath
        val missing2 = File(appContext.filesDir, "Upix/none_2.png").absolutePath

        val shared = shareImageOutputs(
            context = appContext,
            rawOutputs = listOf(missing1, missing2),
            logRepository = logRepository
        )

        assertFalse(shared)
        assertTrue(logRepository.logs.value.any { it.message.contains("Cannot resolve any share output URIs") })
    }

    @Test
    fun `manifest configures MainActivity as singleTask with SEND and SEND_MULTIPLE image filters`() {
        val pm = appContext.packageManager
        val packageInfo = pm.getPackageInfo(
            appContext.packageName,
            PackageManager.PackageInfoFlags.of(PackageManager.GET_ACTIVITIES.toLong())
        )
        val activityInfo = packageInfo.activities?.firstOrNull { it.name == MainActivity::class.java.name }

        assertNotNull(activityInfo)
        assertEquals(ActivityInfo.LAUNCH_SINGLE_TASK, activityInfo!!.launchMode)

        val singleSend = Intent(Intent.ACTION_SEND).apply {
            type = "image/jpeg"
            `package` = appContext.packageName
        }
        val multiSend = Intent(Intent.ACTION_SEND_MULTIPLE).apply {
            type = "image/*"
            `package` = appContext.packageName
        }
        val singleResolved = pm.queryIntentActivities(singleSend, PackageManager.ResolveInfoFlags.of(0L))
        val multiResolved = pm.queryIntentActivities(multiSend, PackageManager.ResolveInfoFlags.of(0L))

        assertTrue(singleResolved.any { it.activityInfo.name == MainActivity::class.java.name })
        assertTrue(multiResolved.any { it.activityInfo.name == MainActivity::class.java.name })
    }
}
