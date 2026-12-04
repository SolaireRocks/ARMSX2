// SPDX-License-Identifier: GPL-3.0+
package com.armsx2.ui.bugreport

import android.content.Context
import com.armsx2.bugreport.BugReport
import com.armsx2.bugreport.DiagnosticsExport
import com.armsx2.i18n.I18n
import com.armsx2.ui.ps2.ps2Toast
import java.util.concurrent.atomic.AtomicBoolean
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

private val saving = AtomicBoolean(false)

/**
 * Saves the logs zip ([DiagnosticsExport]) in the background and says where it went. A second press
 * while one is being written does nothing.
 */
fun saveLogs(context: Context) {
    if (!saving.compareAndSet(false, true)) return
    val app = context.applicationContext
    ps2Toast(app, I18n.get("bugreport.saveLogs.saving"))
    BugReport.scope.launch {
        val result = try {
            DiagnosticsExport.export(app)
        } finally {
            saving.set(false)
        }
        withContext(Dispatchers.Main) {
            val text = when (result) {
                is DiagnosticsExport.Result.Saved -> String.format(I18n.get("bugreport.saveLogs.saved"), result.where)
                is DiagnosticsExport.Result.Failed -> String.format(I18n.get("bugreport.saveLogs.failed"), result.reason)
            }
            ps2Toast(app, text, long = true)
        }
    }
}
