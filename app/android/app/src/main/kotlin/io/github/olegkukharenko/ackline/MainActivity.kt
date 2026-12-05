// SPDX-License-Identifier: Apache-2.0
package io.github.olegkukharenko.ackline

import android.Manifest
import android.content.Intent
import android.content.pm.PackageManager
import android.os.Build
import android.os.Bundle
import io.flutter.embedding.android.FlutterActivity
import io.flutter.embedding.engine.FlutterEngine
import io.flutter.plugin.common.MethodChannel

// Exposes the launch intent's extras to Dart so tests can configure and start
// a measurement without touching the screen, e.g.
//   adb shell am start -n io.github.olegkukharenko.ackline/.MainActivity \
//       --es priority high --es phy 2M --ei mtu 247 --ei ack_every 64 --ez reset true --ez autostart true
// reset clears the stored records first; without it the app resumes from them.
class MainActivity : FlutterActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        // Android 13+: the foreground service runs without it, but its
        // notification (the vehicle state) is only shown with it.
        if (Build.VERSION.SDK_INT >= 33 &&
            checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), 1)
        }
    }

    override fun configureFlutterEngine(flutterEngine: FlutterEngine) {
        super.configureFlutterEngine(flutterEngine)
        // Foreground service for the session (see SessionService).
        MethodChannel(flutterEngine.dartExecutor.binaryMessenger, "ackline/service")
            .setMethodCallHandler { call, result ->
                val text = call.argument<String>("text") ?: "Session running"
                try {
                    when (call.method) {
                        "start" -> {
                            val i = Intent(this, SessionService::class.java)
                                .putExtra(SessionService.EXTRA_TEXT, text)
                            startForegroundService(i)
                            result.success(true)
                        }
                        "update" -> {
                            SessionService.update(this, text)
                            result.success(true)
                        }
                        "stop" -> {
                            stopService(Intent(this, SessionService::class.java))
                            result.success(true)
                        }
                        else -> result.notImplemented()
                    }
                } catch (e: Exception) {
                    // e.g. ForegroundServiceStartNotAllowedException when the
                    // activity was started while not visible
                    result.error("service", e.toString(), null)
                }
            }
        MethodChannel(flutterEngine.dartExecutor.binaryMessenger, "ackline/launch")
            .setMethodCallHandler { call, result ->
                if (call.method != "extras") {
                    result.notImplemented()
                    return@setMethodCallHandler
                }
                val extras = intent?.extras
                val map = HashMap<String, Any?>()
                extras?.getString("priority")?.let { map["priority"] = it }
                extras?.getString("phy")?.let { map["phy"] = it }
                if (extras?.containsKey("ack_every") == true) map["ack_every"] = extras.getInt("ack_every")
                if (extras?.containsKey("mtu") == true) map["mtu"] = extras.getInt("mtu")
                if (extras?.containsKey("ack_interval") == true) map["ack_interval"] = extras.getInt("ack_interval")
                if (extras?.containsKey("autostart") == true) map["autostart"] = extras.getBoolean("autostart")
                if (extras?.containsKey("reset") == true) map["reset"] = extras.getBoolean("reset")
                result.success(map)
            }
    }
}
