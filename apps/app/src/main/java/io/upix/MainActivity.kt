package io.upix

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
import io.upix.ui.theme.UpixTheme
import io.upix.util.extractSharedImageUris
import io.upix.util.markShareIntentConsumed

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
}
