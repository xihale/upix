package io.upix

import android.app.NotificationManager
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Bundle
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.appcompat.app.AppCompatActivity
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.runtime.mutableStateOf
import androidx.compose.ui.ExperimentalComposeUiApi
import androidx.compose.ui.Modifier
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.semantics.testTagsAsResourceId
import io.upix.service.ProcessingKeepAliveService
import io.upix.ui.theme.UpixTheme
import io.upix.util.extractSharedImageUris
import io.upix.util.markShareIntentConsumed
import io.upix.util.openImageOutput

data class IncomingShareBatch(
    val id: Long,
    val uris: List<Uri>
)

class MainActivity : AppCompatActivity() {
    private var nextShareBatchId = 0L
    private val pendingShareBatch = mutableStateOf<IncomingShareBatch?>(null)

    @OptIn(ExperimentalComposeUiApi::class)
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val container = (application as UpixApplication).container
        if (savedInstanceState == null) {
            ingestIncomingShareIntent(intent, container)
            handleNotificationResultIntent(intent, container)
        }
        enableEdgeToEdge()
        setContent {
            UpixTheme {
                Surface(
                    modifier = Modifier
                        .fillMaxSize()
                        .semantics { testTagsAsResourceId = true },
                    color = MaterialTheme.colorScheme.background
                ) {
                    UpixApp(
                        container = container,
                        incomingShareBatch = pendingShareBatch.value,
                        onIncomingShareConsumed = { batchId ->
                            if (pendingShareBatch.value?.id == batchId) {
                                pendingShareBatch.value = null
                            }
                        }
                    )
                }
            }
        }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        val container = (application as UpixApplication).container
        ingestIncomingShareIntent(intent, container)
        handleNotificationResultIntent(intent, container)
    }

    private fun ingestIncomingShareIntent(incomingIntent: Intent?, container: AppContainer) {
        val action = incomingIntent?.action
        if (action != Intent.ACTION_SEND && action != Intent.ACTION_SEND_MULTIPLE) {
            return
        }
        val uris = extractSharedImageUris(
            intent = incomingIntent,
            logRepository = container.logRepository
        )
        markShareIntentConsumed(incomingIntent)
        if (uris.isNotEmpty()) {
            pendingShareBatch.value = IncomingShareBatch(
                id = ++nextShareBatchId,
                uris = uris
            )
        }
    }

    internal fun handleNotificationResultIntent(incomingIntent: Intent?, container: AppContainer): Boolean =
        handleNotificationCompletionIntent(
            context = this,
            incomingIntent = incomingIntent,
            logRepository = container.logRepository
        )
}

private const val EXTRA_NOTIFICATION_INTENT_CONSUMED =
    "io.upix.extra.NOTIFICATION_INTENT_CONSUMED"

internal fun handleNotificationCompletionIntent(
    context: Context,
    incomingIntent: Intent?,
    logRepository: io.upix.data.repository.LogRepository
): Boolean {
    if (incomingIntent == null) {
        return false
    }
    if ((incomingIntent.flags and Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY) != 0) {
        return false
    }
    if (incomingIntent.getBooleanExtra(EXTRA_NOTIFICATION_INTENT_CONSUMED, false)) {
        return false
    }
    val isCompletionIntent =
        incomingIntent.action == ProcessingKeepAliveService.ACTION_OPEN_COMPLETION_OUTPUT ||
            incomingIntent.hasExtra(ProcessingKeepAliveService.EXTRA_NOTIFICATION_OUTPUT_URI) ||
            incomingIntent.hasExtra(ProcessingKeepAliveService.EXTRA_NOTIFICATION_TASK_ID)
    if (!isCompletionIntent) {
        return false
    }

    val outputUri = incomingIntent
        .getStringExtra(ProcessingKeepAliveService.EXTRA_NOTIFICATION_OUTPUT_URI)
        ?.trim()
        ?.takeIf { it.isNotBlank() }

    markNotificationIntentConsumed(incomingIntent)
    (context.getSystemService(Context.NOTIFICATION_SERVICE) as? NotificationManager)
        ?.cancel(ProcessingKeepAliveService.NOTIFICATION_ID_COMPLETION)

    if (outputUri == null) {
        return false
    }
    return openImageOutput(
        context = context,
        rawOutput = outputUri,
        logRepository = logRepository
    )
}

private fun markNotificationIntentConsumed(intent: Intent) {
    intent.putExtra(EXTRA_NOTIFICATION_INTENT_CONSUMED, true)
    intent.removeExtra(ProcessingKeepAliveService.EXTRA_NOTIFICATION_OUTPUT_URI)
    intent.removeExtra(ProcessingKeepAliveService.EXTRA_NOTIFICATION_TASK_ID)
    if (intent.action == ProcessingKeepAliveService.ACTION_OPEN_COMPLETION_OUTPUT) {
        intent.action = null
    }
}
