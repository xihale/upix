package io.upix

import android.app.Application
import android.util.Log

class UpixApplication : Application() {
    companion object {
        private const val TAG = "Upix"
    }

    lateinit var container: AppContainer
        private set

    override fun onCreate() {
        super.onCreate()
        container = AppContainer(this)
        container.warmUpNativeIdentityAsync()
        Log.i(TAG, "Upix Application started")
    }
}
