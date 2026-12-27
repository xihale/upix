package io.upix

import android.app.Activity
import android.app.Application
import android.os.Bundle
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
        registerActivityLifecycleCallbacks(
            object : ActivityLifecycleCallbacks {
                private var startedActivities = 0

                override fun onActivityStarted(activity: Activity) {
                    startedActivities += 1
                    container.processingForegroundCoordinator.setAppInForeground(startedActivities > 0)
                }

                override fun onActivityStopped(activity: Activity) {
                    startedActivities = (startedActivities - 1).coerceAtLeast(0)
                    container.processingForegroundCoordinator.setAppInForeground(startedActivities > 0)
                }

                override fun onActivityCreated(activity: Activity, savedInstanceState: Bundle?) = Unit
                override fun onActivityResumed(activity: Activity) = Unit
                override fun onActivityPaused(activity: Activity) = Unit
                override fun onActivitySaveInstanceState(activity: Activity, outState: Bundle) = Unit
                override fun onActivityDestroyed(activity: Activity) = Unit
            }
        )
        container.warmUpNativeIdentityAsync()
        Log.i(TAG, "Upix Application started")
    }

    override fun onTrimMemory(level: Int) {
        super.onTrimMemory(level)
        if (::container.isInitialized) {
            container.memoryTrimCoordinator.onTrimMemory(level)
        }
    }

    @Suppress("OVERRIDE_DEPRECATION")
    override fun onLowMemory() {
        super.onLowMemory()
        if (::container.isInitialized) {
            container.memoryTrimCoordinator.onLowMemory()
        }
    }
}
