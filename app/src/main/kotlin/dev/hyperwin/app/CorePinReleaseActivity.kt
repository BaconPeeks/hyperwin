package dev.hyperwin.app

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.os.Bundle
import android.os.Handler
import android.os.Looper

/**
 * Lets Windows' virtual processors run on any core (MainActivity does this once the phone is warm).
 *
 * crosvm pins virtual processor n to the phone's core n, so Windows' first processor is stuck on a small core and a
 * busy thread cannot leave it. Android drops those pins whenever the app's core group changes, which leaves the
 * scheduler free to put a busy virtual processor on a fast core (measured: one thread 25 to 70% faster). That used to
 * happen only once the user had switched away and back, so speed depended on it. This invisible screen, in a process
 * of its own, covers the main one for a moment to make the change happen. App and crosvm are in different SELinux
 * domains: the app may not set crosvm's affinity itself.
 */
class CorePinReleaseActivity : Activity() {
    override fun onResume() {
        super.onResume()
        Handler(Looper.getMainLooper()).postDelayed({
            finish()
            @Suppress("DEPRECATION") overridePendingTransition(0, 0)
        }, HOLD_MS)
    }

    companion object {
        private const val HOLD_MS = 600L

        fun start(context: Context) {
            // adb shell setprop debug.hyperwin.keeppins 1: leave crosvm's pins, to compare.
            val keep = runCatching {
                Class.forName("android.os.SystemProperties").getMethod("get", String::class.java)
                    .invoke(null, "debug.hyperwin.keeppins") as String
            }.getOrDefault("")
            if (keep == "1") return
            context.startActivity(Intent(context, CorePinReleaseActivity::class.java)
                .addFlags(Intent.FLAG_ACTIVITY_NO_ANIMATION))
        }
    }
}
