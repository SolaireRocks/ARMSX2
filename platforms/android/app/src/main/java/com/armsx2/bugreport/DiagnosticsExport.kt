// SPDX-License-Identifier: GPL-3.0+
package com.armsx2.bugreport

import android.content.ContentValues
import android.content.Context
import android.os.Build
import android.os.Environment
import android.provider.MediaStore
import com.armsx2.BuildConfig
import com.armsx2.config.ConfigStore
import com.armsx2.runtime.MainActivityRuntime
import kr.co.iefriends.pcsx2.NativeApp
import org.json.JSONObject
import java.io.File
import java.io.InputStream
import java.io.OutputStream
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

/**
 * "Save logs": everything the app knows about recent crashes, in one zip the user keeps, without
 * sending anything anywhere. Unlike a problem report it is not tied to one crash the app decided to
 * ask about, so it also covers a crash that was not prompted for (the app was in the background, the
 * prompt was dismissed, the marker was missed). What goes in:
 *
 *  - `README.txt`: app build (version, commit), device, Android version, the game running now, and
 *    what each file is;
 *  - `logs/`: the app's log folder as it is: `emulog.txt` (the core's log; after a crash it holds the
 *    fault report with registers and a backtrace), the emulog backup (the run before), `session.log`
 *    (stdout/stderr), and `crash-*.txt` (Java crashes);
 *  - `crash-reports/`: the evidence kept at each launch after a crash ([CrashEvidence]): that run's
 *    emulog, logcat, Android's exit records and tombstone or ANR trace. Save states and graphics
 *    dumps are left out;
 *  - `traces/`: every tombstone and ANR trace Android still keeps for the app (API 30+);
 *  - `exit-info.txt`: Android's record of how the app's last processes ended (API 30+);
 *  - `logcat.txt`: the app's system log now, which still holds a process that has just died;
 *  - `settings.json` and `system.json`: the settings and the GPU/driver report.
 *
 * Saved to `Download/ARMSX2/` through MediaStore on Android 10 and up (no permission needed); below
 * that to `exports/` in the data folder.
 */
object DiagnosticsExport {
    sealed interface Result {
        /** [where] is a path the user can find in a file manager. */
        data class Saved(val where: String) : Result
        data class Failed(val reason: String) : Result
    }

    /** Biggest single file copied in, so a runaway log cannot fill the phone. */
    private const val MAX_FILE_BYTES = 96L * 1024 * 1024

    /** Files in a crash folder that are not logs: large, and not needed to find a crash. */
    private val HEAVY = setOf(ReportFiles.SAVESTATE, ReportFiles.GS_DUMP)

    private const val MAX_TRACES = 6

    /** Builds and saves the zip. Blocking: call it from a background thread. Never throws. */
    fun export(context: Context): Result {
        val app = context.applicationContext
        val stamp = SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date())
        val name = "ARMSX2-logs-$stamp.zip"
        return try {
            save(app, name) { out -> write(app, out) }
        } catch (t: Throwable) {
            println("@@BUGREPORT@@ saving logs failed: ${t.javaClass.simpleName}: ${t.message}")
            Result.Failed(t.message ?: t.javaClass.simpleName)
        }
    }

    private fun save(context: Context, name: String, body: (OutputStream) -> Unit): Result {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            val resolver = context.contentResolver
            val folder = Environment.DIRECTORY_DOWNLOADS + "/ARMSX2"
            val values = ContentValues().apply {
                put(MediaStore.MediaColumns.DISPLAY_NAME, name)
                put(MediaStore.MediaColumns.MIME_TYPE, "application/zip")
                put(MediaStore.MediaColumns.RELATIVE_PATH, folder)
                put(MediaStore.MediaColumns.IS_PENDING, 1)
            }
            val uri = resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values)
                ?: return Result.Failed("Downloads is not available")
            try {
                val out = resolver.openOutputStream(uri) ?: throw java.io.IOException("could not open the new file")
                out.use(body)
                resolver.update(uri, ContentValues().apply { put(MediaStore.MediaColumns.IS_PENDING, 0) }, null, null)
            } catch (t: Throwable) {
                runCatching { resolver.delete(uri, null, null) }
                throw t
            }
            return Result.Saved("$folder/$name")
        }
        val base = MainActivityRuntime.dataRootOrNull()?.let(::File) ?: context.getExternalFilesDir(null) ?: context.filesDir
        val dir = File(base, "exports").apply { mkdirs() }
        val file = File(dir, name)
        try {
            file.outputStream().use(body)
        } catch (t: Throwable) {
            file.delete()
            throw t
        }
        return Result.Saved(file.absolutePath)
    }

    private fun write(context: Context, raw: OutputStream) {
        val zip = ZipOutputStream(raw.buffered())
        val notes = StringBuilder()
        fun note(line: String) = notes.appendLine(line)

        fun entry(path: String, block: (OutputStream) -> Unit) {
            zip.putNextEntry(ZipEntry(path))
            try {
                block(zip)
            } finally {
                zip.closeEntry()
            }
        }

        fun file(path: String, f: File) {
            if (!f.isFile) return
            if (f.length() > MAX_FILE_BYTES) {
                note("skipped $path: ${f.length()} bytes is too big")
                return
            }
            runCatching { entry(path) { out -> f.inputStream().use { it.copyTo(out, 64 * 1024) } } }
                .onFailure { note("could not read $path: ${it.message}") }
        }

        fun piece(path: String, block: (OutputStream) -> Unit) {
            runCatching { entry(path, block) }.onFailure { note("could not write $path: ${it.message}") }
        }

        val dataRoot = MainActivityRuntime.dataRootOrNull()

        // The log folders: the data folder's (the core's emulog) and the app's own (session.log,
        // Java crashes). Usually the same folder.
        val logDirs = listOfNotNull(
            dataRoot?.let { File(it, "logs") },
            File(context.getExternalFilesDir(null) ?: context.filesDir, "logs"),
        ).distinctBy { runCatching { it.canonicalPath }.getOrDefault(it.absolutePath) }
        for ((i, dir) in logDirs.withIndex()) {
            val prefix = if (i == 0) "logs/" else "logs-app/"
            for (f in dir.listFiles().orEmpty().sortedBy { it.name }) file(prefix + f.name, f)
        }

        // Evidence the app kept after each crash it noticed.
        val bundles = ReportCollector.bundleRoot(context)
        val crashDirs = bundles.listFiles { f -> f.isDirectory && f.name.startsWith(CrashEvidence.FOLDER_PREFIX) }
            ?.sortedByDescending { it.name }
            .orEmpty()
        for (dir in crashDirs) {
            for (f in dir.listFiles().orEmpty()) {
                if (f.isFile && f.name !in HEAVY) file("crash-reports/${dir.name}/${f.name}", f)
            }
        }

        // Every tombstone and ANR trace Android still has, crash prompt or not.
        val traceNames = mutableListOf<String>()
        runCatching {
            ExitInfo.forEachTrace(context, MAX_TRACES) { record, stream ->
                val time = SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date(record.timestamp))
                val path = if (record.reason == ExitInfo.REASON_CRASH_NATIVE) "traces/$time-pid${record.pid}-tombstone.pb"
                else "traces/$time-pid${record.pid}-anr.txt"
                piece(path) { out -> copyCapped(stream, out) }
                traceNames += path
            }
        }.onFailure { note("could not read the system's traces: ${it.message}") }

        piece("exit-info.txt") { out ->
            out.write(ExitInfo.format(ExitInfo.read(context, 16)).toByteArray(Charsets.UTF_8))
        }

        // The app's own log as it is now: it still has a process that died recently, until the buffer rolls over.
        val cache = File(context.cacheDir, "logs-export").apply { deleteRecursively(); mkdirs() }
        try {
            val logcat = File(cache, "logcat.txt.gz")
            val result = LogcatSnapshot.write(Scrubber(emptyList()), logcat)
            if (result.ok) file("logcat.txt.gz", logcat) else note("logcat: ${result.error}")

            val system = File(cache, "system.json")
            val ok = runCatching { NativeApp.writeSystemReport(system.absolutePath) }.getOrDefault(false)
            if (ok) file("system.json", system) else note("system.json: the native driver report could not be written")
        } finally {
            cache.deleteRecursively()
        }

        val game = MainActivityRuntime.currentGame.value
        piece("settings.json") { out ->
            val doc = JSONObject().put("global", ConfigStore.loadGlobal().toJson())
            val key = game?.settingsKey
            if (key != null) {
                ConfigStore.loadOverrides(key)?.let { doc.put("game_overrides", it) }
                doc.put("settings_key", key)
            }
            out.write(doc.toString(2).toByteArray(Charsets.UTF_8))
        }

        piece("README.txt") { out ->
            out.write(readme(context, game?.let { "${it.title} (${it.serial.orEmpty()})" }, crashDirs, traceNames, notes).toByteArray(Charsets.UTF_8))
        }
        zip.finish()
        zip.flush()
    }

    private fun copyCapped(input: InputStream, out: OutputStream) {
        val buf = ByteArray(64 * 1024)
        var total = 0L
        while (total < MAX_FILE_BYTES) {
            val n = input.read(buf)
            if (n < 0) break
            out.write(buf, 0, n)
            total += n
        }
    }

    private fun readme(context: Context, game: String?, crashDirs: List<File>, traces: List<String>, notes: CharSequence): String = buildString {
        val stamp = SimpleDateFormat("yyyy-MM-dd HH:mm:ss Z", Locale.US)
        appendLine("ARMSX2 logs, saved ${stamp.format(Date())}")
        appendLine()
        appendLine("app      ${BuildConfig.VERSION_NAME} (code ${BuildConfig.VERSION_CODE}, ${BuildConfig.FLAVOR}, channel ${BuildConfig.CHANNEL})")
        appendLine("commit   ${BuildConfig.GIT_COMMIT}")
        appendLine("package  ${context.packageName}")
        appendLine("device   ${Build.MANUFACTURER} ${Build.MODEL} (${Build.DEVICE}, ${Build.HARDWARE})")
        appendLine("android  ${Build.VERSION.RELEASE} (API ${Build.VERSION.SDK_INT})")
        appendLine("abis     ${Build.SUPPORTED_ABIS.joinToString()}")
        appendLine("running  ${game ?: "no game"}")
        appendLine()
        appendLine("Crashes the app kept evidence for (newest first):")
        if (crashDirs.isEmpty()) appendLine("  none")
        for (dir in crashDirs) {
            val marker = CrashEvidence.readMarker(dir)
            val time = dir.name.removePrefix(CrashEvidence.FOLDER_PREFIX).toLongOrNull()?.let { stamp.format(Date(it)) } ?: "?"
            val what = marker?.let { (m, bySystem) -> "${m.title.ifBlank { "?" }} ${m.serial}".trim() + if (bySystem) ", closed by Android" else "" } ?: "?"
            appendLine("  ${dir.name}: game started $time, $what")
        }
        appendLine()
        appendLine("System traces (tombstones are protobuf; read with `protoc --decode_raw` or AOSP's pbtombstone):")
        if (traces.isEmpty()) appendLine("  none (Android 11+ keeps them, for native crashes and ANRs)")
        for (t in traces) appendLine("  $t")
        appendLine()
        appendLine("Where to look:")
        appendLine("  logs/emulog.txt and the emulog backup in logs/: the core's log. A native crash ends with")
        appendLine("    'Host fault: SIG...' then registers and a backtrace, then 'Aborting application.'")
        appendLine("  crash-reports/<crash>/emulog.txt.gz: the log of the run that crashed, kept at the next launch.")
        appendLine("  crash-reports/<crash>/exit-info.txt.gz, tombstone.pb, anr.txt.gz: what Android recorded.")
        appendLine("  logcat.txt.gz: the system log; search for 'F DEBUG', 'FATAL', 'Abort message' or 'lowmemorykiller'.")
        appendLine("  Addresses like libemucore.so+0x1234 are symbolized with the matching build's unstripped")
        appendLine("    libraries (the 'native-symbols' artifact of the GitHub Actions run for the commit above).")
        if (notes.isNotEmpty()) {
            appendLine()
            appendLine("Notes from saving:")
            notes.lineSequence().filter { it.isNotBlank() }.forEach { appendLine("  $it") }
        }
    }
}
