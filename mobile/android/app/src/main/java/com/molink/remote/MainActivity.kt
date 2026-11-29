package com.molink.remote

import android.Manifest
import android.app.DownloadManager
import android.content.ActivityNotFoundException
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.util.Log
import android.view.View
import android.view.WindowManager
import android.webkit.CookieManager
import android.webkit.URLUtil
import android.webkit.ValueCallback
import android.webkit.WebChromeClient
import android.widget.Button
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import androidx.activity.addCallback
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat

class MainActivity : AppCompatActivity() {

    private lateinit var sessionView: SessionView
    private lateinit var hostLabel: TextView
    private lateinit var statusLabel: TextView
    private lateinit var keyStateLabel: TextView
    private lateinit var errorPanel: View
    private lateinit var errorLabel: TextView

    private var target: HostTarget? = null
    private var loginCode: String = ""

    /**
     * The old shell paused the WebView in onPause, which freezes the remote
     * picture as soon as the phone locks or the user switches apps. Keeping it
     * alive is the default; a caller can still opt into the old behaviour.
     */
    private var pauseWebViewInBackground = false

    /** True between onResume and onPause; read by the clipboard bridge. */
    @Volatile
    private var inForeground = false

    private var serviceStarted = false

    private val modifierLatched = linkedMapOf(
        ModifierKeys.CTRL to false,
        ModifierKeys.ALT to false,
        ModifierKeys.SHIFT to false,
        ModifierKeys.WIN to false,
    )
    private val modifierButtons = mutableMapOf<String, Button>()

    private var pendingChooser: ValueCallback<Array<Uri>>? = null
    private var pendingDownload: DownloadRequest? = null

    private val notificationPermissionLauncher =
        registerForActivityResult(ActivityResultContracts.RequestPermission()) {
            // The foreground service runs either way; the notification is just
            // hidden when the user declines on Android 13+.
        }

    private val fileChooserLauncher =
        registerForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
            val callback = pendingChooser
            pendingChooser = null
            if (callback == null) return@registerForActivityResult
            val data = result.data
            if (result.resultCode != RESULT_OK || data == null) {
                callback.onReceiveValue(null)
                return@registerForActivityResult
            }
            val uris = ArrayList<Uri>()
            val clip = data.clipData
            if (clip != null) {
                for (index in 0 until clip.itemCount) {
                    clip.getItemAt(index)?.uri?.let { uris.add(it) }
                }
            } else {
                data.data?.let { uris.add(it) }
            }
            if (uris.isEmpty()) {
                callback.onReceiveValue(null)
                return@registerForActivityResult
            }
            uris.forEach { uri ->
                try {
                    contentResolver.takePersistableUriPermission(
                        uri,
                        Intent.FLAG_GRANT_READ_URI_PERMISSION,
                    )
                } catch (_: SecurityException) {
                    // Some providers do not offer persistable grants.
                }
            }
            callback.onReceiveValue(uris.toTypedArray())
        }

    private val writePermissionLauncher =
        registerForActivityResult(ActivityResultContracts.RequestPermission()) { granted ->
            val request = pendingDownload
            pendingDownload = null
            if (granted && request != null) {
                performDownload(request)
            } else {
                toast(R.string.storage_permission_denied)
            }
        }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        val host = intent.getStringExtra(EXTRA_HOST).orEmpty()
        val port = intent.getIntExtra(EXTRA_PORT, HostTarget.DEFAULT_PORT)
        if (host.isBlank()) {
            finish()
            return
        }
        pauseWebViewInBackground = intent.getBooleanExtra(EXTRA_PAUSE_IN_BACKGROUND, false)
        val destination = HostTarget(host, port)
        target = destination
        loginCode = intent.getStringExtra(EXTRA_CODE).orEmpty().trim()
        val clientToken = intent.getStringExtra(EXTRA_CLIENT_TOKEN)
            ?.trim()
            ?.takeIf { it.isNotEmpty() }

        hostLabel = findViewById(R.id.text_host)
        statusLabel = findViewById(R.id.text_status)
        keyStateLabel = findViewById(R.id.text_key_state)
        errorPanel = findViewById(R.id.error_panel)
        errorLabel = findViewById(R.id.text_error)
        hostLabel.text = destination.authority
        statusLabel.setText(R.string.status_loading)

        val container = findViewById<FrameLayout>(R.id.session_container)
        sessionView = SessionView(this).also { view ->
            // Index 0: the error panel comes from the layout and must stay
            // above the WebView.
            container.addView(
                view,
                0,
                FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.MATCH_PARENT,
                    FrameLayout.LayoutParams.MATCH_PARENT,
                ),
            )
            view.onFileChooser = ::showFileChooser
            view.onDownload = ::onDownload
            view.onPageChanged = ::onPageChanged
            view.onLoadError = ::onLoadError
            view.onSessionEnded = ::onSessionEnded
            view.onHostName = ::onHostName
            view.isForeground = { inForeground }
        }
        sessionView.load(destination, clientToken, loginCode)
        setupKeyBar()

        findViewById<Button>(R.id.button_keyboard).setOnClickListener {
            sessionView.toggleKeyboard()
        }
        findViewById<Button>(R.id.button_reload).setOnClickListener {
            sessionView.reload()
        }
        findViewById<Button>(R.id.button_host).setOnClickListener {
            finish()
        }
        findViewById<Button>(R.id.button_retry).setOnClickListener {
            hideError()
            sessionView.retry()
        }

        onBackPressedDispatcher.addCallback(this) {
            if (sessionView.webView.canGoBack()) {
                sessionView.webView.goBack()
            } else {
                finish()
            }
        }
    }

    override fun onStart() {
        super.onStart()
        // Android 12+ refuses a foreground-service start from the background;
        // the activity is visible here, which is the one safe moment.
        maybeStartSessionService()
    }

    override fun onResume() {
        super.onResume()
        inForeground = true
        if (::sessionView.isInitialized) sessionView.webView.onResume()
    }

    override fun onPause() {
        inForeground = false
        if (::sessionView.isInitialized) {
            // Keep the renderer alive while the screen is off or another app
            // is in front; the session is still supposed to be running. Only
            // callers that ask for the old behaviour pause rendering here.
            if (pauseWebViewInBackground) sessionView.webView.onPause()
            CookieManager.getInstance().flush()
        }
        super.onPause()
    }

    override fun onStop() {
        inForeground = false
        super.onStop()
    }

    override fun onDestroy() {
        SessionService.stop(this)
        if (::sessionView.isInitialized) sessionView.destroy()
        super.onDestroy()
    }

    private fun maybeStartSessionService() {
        if (serviceStarted) return
        val destination = target ?: return
        serviceStarted = true
        SessionService.start(this, destination, loginCode)
        requestNotificationPermission()
    }

    private fun requestNotificationPermission() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU) return
        if (ContextCompat.checkSelfPermission(
                this,
                Manifest.permission.POST_NOTIFICATIONS,
            ) != PackageManager.PERMISSION_GRANTED
        ) {
            notificationPermissionLauncher.launch(Manifest.permission.POST_NOTIFICATIONS)
        }
    }

    /**
     * Bottom key strip: four latched modifiers, a row of single keys and a row
     * of common combinations. Every press goes to the page's `molinkKeys`
     * bridge (see lib/shell-keys.ts), which dispatches the keyboard events the
     * existing forwarding path already understands.
     */
    private fun setupKeyBar() {
        val body = findViewById<View>(R.id.key_bar_body)
        val toggle = findViewById<Button>(R.id.button_keys_toggle)
        toggle.setOnClickListener {
            val show = body.visibility != View.VISIBLE
            body.visibility = if (show) View.VISIBLE else View.GONE
            toggle.setText(if (show) R.string.keys_hide else R.string.keys_show)
        }

        val modifiers = findViewById<LinearLayout>(R.id.key_row_modifiers)
        addModifierButton(modifiers, ModifierKeys.CTRL, R.string.key_ctrl)
        addModifierButton(modifiers, ModifierKeys.ALT, R.string.key_alt)
        addModifierButton(modifiers, ModifierKeys.SHIFT, R.string.key_shift)
        addModifierButton(modifiers, ModifierKeys.WIN, R.string.key_win)

        val keys = findViewById<LinearLayout>(R.id.key_row_keys)
        for (label in listOf("Esc", "Tab", "↑", "↓", "←", "→", "Enter", "⌫")) {
            addKeyButton(keys, label) { sendKey(label) }
        }

        val combos = findViewById<LinearLayout>(R.id.key_row_combos)
        for (combo in ModifierKeys.COMBOS) {
            addKeyButton(combos, ModifierKeys.displayLabel(combo)) {
                sessionView.sendKeyPress(combo)
            }
        }
        refreshModifiers()
    }

    private fun addModifierButton(parent: LinearLayout, modifier: String, labelRes: Int) {
        val button = inflateKey(parent)
        button.setText(labelRes)
        button.setOnClickListener {
            modifierLatched[modifier] = !(modifierLatched[modifier] ?: false)
            refreshModifiers()
        }
        modifierButtons[modifier] = button
        parent.addView(button)
    }

    private fun addKeyButton(parent: LinearLayout, label: String, onPress: () -> Unit) {
        val button = inflateKey(parent)
        button.text = label
        button.setOnClickListener { onPress() }
        parent.addView(button)
    }

    private fun inflateKey(parent: LinearLayout): Button =
        layoutInflater.inflate(R.layout.key_button, parent, false) as Button

    private fun refreshModifiers() {
        for ((modifier, button) in modifierButtons) {
            button.isSelected = modifierLatched[modifier] == true
        }
        val active = ModifierKeys.ORDER.filter { modifierLatched[it] == true }
        keyStateLabel.text = active.joinToString("+") { ModifierKeys.modifierLabel(it) }
        keyStateLabel.visibility = if (active.isEmpty()) View.GONE else View.VISIBLE
    }

    /** A key tap with whatever modifiers are latched right now. */
    private fun sendKey(label: String) {
        sessionView.sendKeyPress(
            ModifierKeys.press(
                ctrl = modifierLatched[ModifierKeys.CTRL] == true,
                alt = modifierLatched[ModifierKeys.ALT] == true,
                shift = modifierLatched[ModifierKeys.SHIFT] == true,
                win = modifierLatched[ModifierKeys.WIN] == true,
                label = label,
            ),
        )
    }

    private fun onPageChanged(state: PageState) {
        statusLabel.setText(
            when (state) {
                PageState.LOADING -> R.string.status_loading
                PageState.READY -> R.string.status_ready
                PageState.ERROR -> R.string.status_error
            },
        )
        when (state) {
            // Show the panel immediately; the background diagnosis replaces
            // this placeholder message when it arrives.
            PageState.ERROR -> showError(getString(R.string.web_error_title))
            PageState.LOADING, PageState.READY -> hideError()
        }
    }

    /**
     * The main frame failed and [SessionView] resolved an actionable message
     * (which host switch to enable, or the HTTP status/code).
     */
    private fun onLoadError(message: String) {
        showError(message)
    }

    private fun showError(message: String? = null) {
        if (message != null) errorLabel.text = message
        errorPanel.visibility = View.VISIBLE
        errorPanel.bringToFront()
    }

    private fun hideError() {
        errorPanel.visibility = View.GONE
    }

    /**
     * The page reports a terminal session end (host closed it, the code was
     * rejected, reconnects were abandoned, or the user closed the tab).
     * Transient disconnects never get here: the page retries them itself.
     *
     * Without this the foreground service lived until the activity was
     * destroyed, keeping the notification (and the process) alive for a
     * session that was already over. `serviceStarted` is cleared so a
     * reconnect within this activity can take the service back.
     */
    private fun onSessionEnded(reason: SessionEndReason) {
        Log.i(TAG, "session ended: ${reason.wire}")
        serviceStarted = false
        SessionService.stop(this)
        statusLabel.setText(R.string.status_disconnected)
    }

    /**
     * The host's own device name from the welcome. It labels the recent-host
     * row (`设备名 · host:port`) instead of the address the user typed. The
     * store keeps a previous label when the name is blank.
     */
    private fun onHostName(name: String) {
        val destination = target ?: return
        // A welcome means the page is connected again; if the service was
        // released after a previous end, take it back — but only while the
        // activity is visible, since Android 12+ blocks background starts.
        if (inForeground) maybeStartSessionService()
        statusLabel.setText(R.string.status_ready)
        Thread {
            try {
                RecentHostStore(this).record(destination, name)
            } catch (error: Exception) {
                Log.w(TAG, "could not store host name", error)
            }
        }.apply { isDaemon = true }.start()
    }

    private fun showFileChooser(
        params: WebChromeClient.FileChooserParams,
        callback: ValueCallback<Array<Uri>>,
    ): Boolean {
        pendingChooser?.onReceiveValue(null)
        pendingChooser = callback

        val accept = params.acceptTypes
            .map { it.trim() }
            .filter { it.isNotEmpty() && it.contains('/') && it != "*/*" }
            .distinct()
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
            if (accept.isNotEmpty()) {
                putExtra(Intent.EXTRA_MIME_TYPES, accept.toTypedArray())
            }
            putExtra(
                Intent.EXTRA_ALLOW_MULTIPLE,
                params.mode == WebChromeClient.FileChooserParams.MODE_OPEN_MULTIPLE,
            )
        }
        return try {
            fileChooserLauncher.launch(intent)
            true
        } catch (_: ActivityNotFoundException) {
            pendingChooser = null
            callback.onReceiveValue(null)
            toast(R.string.file_picker_unavailable)
            false
        }
    }

    private fun onDownload(request: DownloadRequest) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q &&
            ContextCompat.checkSelfPermission(
                this,
                Manifest.permission.WRITE_EXTERNAL_STORAGE,
            ) != PackageManager.PERMISSION_GRANTED
        ) {
            pendingDownload = request
            writePermissionLauncher.launch(Manifest.permission.WRITE_EXTERNAL_STORAGE)
            return
        }
        performDownload(request)
    }

    private fun performDownload(request: DownloadRequest) {
        val guessed = URLUtil.guessFileName(
            request.url,
            request.contentDisposition,
            request.mimeType,
        )
        val name = Downloads.sanitizeName(guessed)
        val mime = request.mimeType?.takeIf { it.isNotBlank() }
            ?: "application/octet-stream"

        when {
            request.url.startsWith("blob:", ignoreCase = true) -> {
                // The blob lives in the renderer; the page streams it to the
                // JavascriptInterface instead of DownloadManager.
                sessionView.saveBlobUrl(request.url, name, mime)
                toast(R.string.download_started)
            }
            request.url.startsWith("data:", ignoreCase = true) -> {
                val ok = Downloads.writeDataUri(this, request.url, name, mime)
                toast(if (ok) R.string.download_saved else R.string.download_failed)
            }
            request.url.startsWith("http://", ignoreCase = true) ||
                request.url.startsWith("https://", ignoreCase = true) -> {
                enqueueDownload(request, name, mime)
            }
            else -> toast(R.string.download_unsupported)
        }
    }

    private fun enqueueDownload(request: DownloadRequest, name: String, mime: String) {
        val manager = getSystemService(Context.DOWNLOAD_SERVICE) as DownloadManager
        val download = DownloadManager.Request(Uri.parse(request.url)).apply {
            setTitle(name)
            setDescription(getString(R.string.download_description))
            setMimeType(mime)
            setNotificationVisibility(
                DownloadManager.Request.VISIBILITY_VISIBLE_NOTIFY_COMPLETED,
            )
            setDestinationInExternalPublicDir(Environment.DIRECTORY_DOWNLOADS, name)
            val cookie = CookieManager.getInstance().getCookie(request.url)
            if (!cookie.isNullOrEmpty()) addRequestHeader("Cookie", cookie)
            if (!request.userAgent.isNullOrEmpty()) {
                addRequestHeader("User-Agent", request.userAgent)
            }
        }
        try {
            manager.enqueue(download)
            toast(R.string.download_started)
        } catch (_: Exception) {
            toast(R.string.download_failed)
        }
    }

    private fun toast(resId: Int) {
        Toast.makeText(this, resId, Toast.LENGTH_SHORT).show()
    }

    companion object {
        private const val TAG = "MainActivity"

        const val EXTRA_HOST = "host"
        const val EXTRA_PORT = "port"
        const val EXTRA_CODE = "code"
        const val EXTRA_CLIENT_TOKEN = "client_token"

        /** Opt back into the old "pause the WebView in onPause" behaviour. */
        const val EXTRA_PAUSE_IN_BACKGROUND = "pause_in_background"
    }
}
