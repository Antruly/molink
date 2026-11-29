package com.molink.remote

import android.annotation.SuppressLint
import android.content.Context
import android.content.Intent
import android.graphics.Bitmap
import android.graphics.Color
import android.net.Uri
import android.util.AttributeSet
import android.util.Base64
import android.util.Log
import android.view.MotionEvent
import android.view.View
import android.view.inputmethod.InputMethodManager
import android.webkit.CookieManager
import android.webkit.JavascriptInterface
import android.webkit.ValueCallback
import android.webkit.WebChromeClient
import android.webkit.WebResourceError
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import android.webkit.WebSettings
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.FrameLayout
import android.widget.Toast
import org.json.JSONObject
import java.io.ByteArrayOutputStream
import java.io.InputStream
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicLong

enum class PageState { LOADING, READY, ERROR }

data class DownloadRequest(
    val url: String,
    val userAgent: String?,
    val contentDisposition: String?,
    val mimeType: String?,
    val contentLength: Long,
)

/**
 * The WebView half of the shell: page configuration, the touch-to-mouse
 * bridge and the native file/download endpoints.
 *
 * Raw touches over the picture are intercepted in JavaScript, forwarded to
 * [TouchGestures] (pure Kotlin, unit-tested), and turned back into synthetic
 * pointer events on the picture. The page's desktop surface listens for
 * pointer events and treats a touch as a held left button, so forwarding raw
 * touches would drag with a button down instead of moving the pointer.
 * Injecting pointer events lets the shell keep touchpad semantics (single
 * finger = move, long press = held left button, two-finger tap = right click,
 * two fingers = wheel/pinch) while every touch outside the picture still goes
 * to the normal Web UI untouched.
 */
@SuppressLint("SetJavaScriptEnabled")
class SessionView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
) : FrameLayout(context, attrs) {

    val webView: WebView = WebView(context)

    /** Set by MainActivity: opens ACTION_OPEN_DOCUMENT for `<input type=file>`. */
    var onFileChooser: ((WebChromeClient.FileChooserParams, ValueCallback<Array<Uri>>) -> Boolean)? = null

    /** Set by MainActivity: DownloadManager / blob bridge. */
    var onDownload: ((DownloadRequest) -> Unit)? = null

    var onPageChanged: ((PageState) -> Unit)? = null

    /**
     * Set by MainActivity: the main frame failed and this is the actionable
     * message to show above the picture. Always called on the main thread.
     * The diagnosis runs on a background thread, so this can arrive a little
     * after [onPageChanged] reported [PageState.ERROR].
     */
    var onLoadError: ((String) -> Unit)? = null

    /**
     * Set by MainActivity: the host page reported a terminal session end
     * (`window.MolinkSession.ended`). Called on the main thread.
     */
    var onSessionEnded: ((SessionEndReason) -> Unit)? = null

    /**
     * Set by MainActivity: the host page reported its `device_name` from the
     * welcome (`window.MolinkSession.hostName`). Called on the main thread.
     */
    var onHostName: ((String) -> Unit)? = null

    /**
     * Read by the clipboard bridge from WebView's JavaBridge thread. Set by
     * MainActivity to "the activity is resumed"; Android 10+ only lets the
     * focused app read the clipboard, so an unfocused shell reports a
     * background error instead of an empty string.
     */
    @Volatile
    var isForeground: () -> Boolean = { false }

    private val mainHandler = android.os.Handler(android.os.Looper.getMainLooper())
    private var allowedHost = ""
    private var allowedPort = 0

    /** The URL the session was opened with; [retry] reloads exactly this. */
    private var sessionUrl: String? = null

    /** True once destroy() ran; background probes must not touch the UI then. */
    @Volatile
    private var destroyed = false

    /**
     * Set by onPageStarted and cleared only by a new main-frame load. A 403
     * body still finishes loading, and its onPageFinished must not mark the
     * page READY and hide the error panel again.
     */
    private var mainFrameFailed = false

    /**
     * Bumped on every main-frame start. A probe captures it and its result is
     * dropped when a newer load (for example the Retry button) has begun, so
     * a slow old probe cannot cover a fresh, possibly successful page.
     */
    private var loadGeneration = 0

    /** True while the WebView is on the host page the bridge is allowed to serve. */
    @Volatile
    private var trustedPage = false

    private val downloadSinks = ConcurrentHashMap<String, Downloads.Sink>()
    private val nextDownloadId = AtomicLong(1)
    private val touchBridge = TouchBridge()

    init {
        setBackgroundColor(Color.BLACK)
        webView.setBackgroundColor(Color.BLACK)
        addView(webView, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))
        configure(webView)
        webView.addJavascriptInterface(DownloadBridge(), "MoLinkDownload")
        webView.addJavascriptInterface(touchBridge, "MoLinkTouch")
        // Responses are JSON strings; the page side is lib/shell-clipboard.ts.
        webView.addJavascriptInterface(
            MolinkClipboard(context, trusted = { trustedPage }, foreground = { isForeground() }),
            "MolinkClipboard",
        )
        // The page tells the shell when a session really ended and, once
        // connected, what the host machine is called. See lib/shell-session.ts.
        webView.addJavascriptInterface(
            MolinkSessionBridge(
                trusted = { trustedPage },
                onEnded = { reason -> mainHandler.post { onSessionEnded?.invoke(reason) } },
                onHostName = { name -> mainHandler.post { onHostName?.invoke(name) } },
            ),
            "MolinkSession",
        )
    }

    @SuppressLint("SetJavaScriptEnabled")
    private fun configure(view: WebView) {
        val settings = view.settings
        settings.javaScriptEnabled = true
        settings.domStorageEnabled = true
        settings.databaseEnabled = true
        settings.mediaPlaybackRequiresUserGesture = false
        settings.mixedContentMode = WebSettings.MIXED_CONTENT_COMPATIBILITY_MODE
        settings.setSupportZoom(false)
        settings.builtInZoomControls = false
        settings.displayZoomControls = false
        settings.loadWithOverviewMode = true
        settings.useWideViewPort = true
        settings.cacheMode = WebSettings.LOAD_DEFAULT
        settings.allowFileAccess = false
        // content:// access stays on: the file chooser hands upload URIs to
        // the renderer through it.
        settings.allowContentAccess = true
        settings.javaScriptCanOpenWindowsAutomatically = false
        settings.setSupportMultipleWindows(false)
        settings.userAgentString = settings.userAgentString + " moLinkAndroid/0.1"

        view.isHorizontalScrollBarEnabled = false
        view.isVerticalScrollBarEnabled = false
        view.overScrollMode = View.OVER_SCROLL_NEVER

        CookieManager.getInstance().setAcceptCookie(true)
        CookieManager.getInstance().setAcceptThirdPartyCookies(view, true)

        // The page's key forwarding requires document.hasFocus(); a touch that
        // lands after the top bar or the IME had focus must return focus to
        // the WebView, otherwise the pinch's Ctrl key would be dropped.
        view.setOnTouchListener { _, event ->
            if (event.actionMasked == MotionEvent.ACTION_DOWN) {
                view.requestFocus()
            }
            false
        }

        view.webViewClient = ShellClient()
        view.webChromeClient = ShellChromeClient()
        view.setDownloadListener { url, userAgent, contentDisposition, mimeType, contentLength ->
            if (!url.isNullOrEmpty()) {
                onDownload?.invoke(
                    DownloadRequest(url, userAgent, contentDisposition, mimeType, contentLength),
                )
            }
        }
    }

    fun load(target: HostTarget, clientToken: String?, code: String) {
        allowedHost = target.host
        allowedPort = target.port
        val url = target.sessionUrl(clientToken, code)
        sessionUrl = url
        webView.loadUrl(url)
    }

    fun reload() {
        webView.reload()
    }

    /**
     * The error panel's Retry button. [webView.reload] would reload whatever
     * error document Chromium committed, so go back to the URL the session was
     * opened with instead.
     */
    fun retry() {
        val url = sessionUrl
        if (url.isNullOrEmpty()) {
            webView.reload()
        } else {
            webView.loadUrl(url)
        }
    }

    fun toggleKeyboard() {
        val manager = context.getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
        if (manager.isAcceptingText) {
            manager.hideSoftInputFromWindow(webView.windowToken, 0)
            webView.clearFocus()
            return
        }
        webView.requestFocus()
        webView.evaluateJavascript(
            "window.__molinkFocusKeyboard && window.__molinkFocusKeyboard()",
        ) {
            mainHandler.postDelayed({
                manager.showSoftInput(webView, InputMethodManager.SHOW_IMPLICIT)
            }, 80)
        }
    }

    /**
     * Hands one toolbar press to the page (`window.molinkKeys`), which turns it
     * into the keydown/keyup pairs the existing key forwarding already sends
     * to the host. A plain key with no modifier arrives as an ordinary press.
     */
    fun sendKeyPress(press: KeyPress) {
        if (press.key.isEmpty()) return
        // Tapping a native toolbar button can move view focus away from the
        // WebView; the page's key forwarding requires document.hasFocus().
        webView.requestFocus()
        webView.evaluateJavascript(ModifierKeys.callScript(press), null)
    }

    /**
     * Runs in the page so a `blob:` URL can be read (it is renderer-local and
     * DownloadManager cannot fetch it). The page streams 192 KiB base64 chunks
     * to [DownloadBridge], which writes them into Download/.
     */
    fun saveBlobUrl(url: String, fallbackName: String, mime: String) {
        val script = "window.__molinkSaveBlob && window.__molinkSaveBlob(" +
            JSONObject.quote(url) + "," +
            JSONObject.quote(fallbackName) + "," +
            JSONObject.quote(mime) + ")"
        webView.evaluateJavascript(script, null)
    }

    fun destroy() {
        destroyed = true
        mainHandler.removeCallbacksAndMessages(null)
        downloadSinks.values.forEach { it.abort() }
        downloadSinks.clear()
        webView.stopLoading()
        webView.loadUrl("about:blank")
        webView.clearHistory()
        webView.removeAllViews()
        webView.destroy()
    }

    private fun injectBridge() {
        webView.evaluateJavascript(BRIDGE_JS, null)
    }

    private fun updateTrusted(url: String?) {
        if (url.isNullOrEmpty()) {
            trustedPage = false
            return
        }
        val uri = Uri.parse(url)
        trustedPage = (uri.scheme == "http" || uri.scheme == "https") &&
            uri.host == allowedHost && uri.port == allowedPort
    }

    private fun openExternal(uri: Uri) {
        try {
            val intent = Intent(Intent.ACTION_VIEW, uri)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            context.startActivity(intent)
        } catch (_: Exception) {
            // No handler for this scheme.
        }
    }

    private data class ProbeResult(
        val statusCode: Int,
        val body: String?,
        val error: Throwable?,
    )

    /**
     * One short GET of the page that just failed, run off the main thread.
     * It is only used to read the host's JSON error `code` (403 bodies) and to
     * learn whether the failure was a refused connection or a TLS handshake,
     * so a few kilobytes are enough and redirects are followed.
     */
    private fun probe(url: String): ProbeResult {
        var connection: HttpURLConnection? = null
        return try {
            val opened = URL(url).openConnection() as HttpURLConnection
            connection = opened
            opened.connectTimeout = PROBE_TIMEOUT_MS
            opened.readTimeout = PROBE_TIMEOUT_MS
            opened.instanceFollowRedirects = true
            opened.requestMethod = "GET"
            opened.setRequestProperty("Accept", "application/json, text/plain, */*")
            val status = opened.responseCode
            val stream = if (status >= 400) opened.errorStream else opened.inputStream
            val body = stream?.use { readLimited(it) }
            ProbeResult(status, body, null)
        } catch (error: Throwable) {
            ProbeResult(0, null, error)
        } finally {
            try {
                connection?.disconnect()
            } catch (_: Throwable) {
                // Closing an already-failed connection is not interesting.
            }
        }
    }

    private fun readLimited(stream: InputStream): String {
        val out = ByteArrayOutputStream()
        val buffer = ByteArray(1024)
        var total = 0
        while (total < MAX_ERROR_BODY) {
            val read = stream.read(buffer, 0, minOf(buffer.size, MAX_ERROR_BODY - total))
            if (read < 0) break
            out.write(buffer, 0, read)
            total += read
        }
        return out.toString("UTF-8")
    }

    /** Resolves a [ConnectDiagnosis.Result] to the string the panel shows. */
    private fun diagnosisMessage(
        statusCode: Int,
        body: String?,
        error: Throwable?,
    ): String? {
        val result = ConnectDiagnosis.diagnose(statusCode, body, error) ?: return null
        return context.getString(result.messageRes, *result.args.toTypedArray())
    }

    private fun postLoadError(message: String, generation: Int) {
        mainHandler.post {
            if (!destroyed && generation == loadGeneration) onLoadError?.invoke(message)
        }
    }

    /** A 4xx/5xx response: read the body for its `code` field, then explain. */
    private fun diagnoseHttpError(url: String?, statusCode: Int) {
        val generation = loadGeneration
        if (statusCode <= 0) {
            postLoadError(context.getString(R.string.web_error_title), generation)
            return
        }
        if (url.isNullOrEmpty()) {
            postLoadError(context.getString(R.string.web_http_error, statusCode), generation)
            return
        }
        Thread {
            val probe = probe(url)
            val message = diagnosisMessage(statusCode, probe.body, null)
                ?: context.getString(R.string.web_http_error, statusCode)
            postLoadError(message, generation)
        }.apply { isDaemon = true }.start()
    }

    /**
     * A transport-level failure: probe the same URL so the exception type can
     * tell a refused connection from a TLS handshake. The WebView's own error
     * code is the fallback for the cases the probe cannot reproduce.
     */
    private fun diagnoseLoadFailure(url: String?, errorCode: Int, detail: String) {
        val generation = loadGeneration
        val fallback = context.getString(R.string.web_error, detail)
        if (url.isNullOrEmpty()) {
            postLoadError(fallbackFor(errorCode, fallback), generation)
            return
        }
        Thread {
            val probe = probe(url)
            val message = diagnosisMessage(probe.statusCode, probe.body, probe.error)
                ?: fallbackFor(errorCode, fallback)
            postLoadError(message, generation)
        }.apply { isDaemon = true }.start()
    }

    private fun fallbackFor(errorCode: Int, fallback: String): String = when (errorCode) {
        WebViewClient.ERROR_FAILED_SSL_HANDSHAKE ->
            context.getString(R.string.web_https_required)
        WebViewClient.ERROR_CONNECT, WebViewClient.ERROR_HOST_LOOKUP ->
            context.getString(R.string.web_connect_failed)
        else -> fallback
    }

    private inner class ShellClient : WebViewClient() {

        override fun onPageStarted(view: WebView?, url: String?, favicon: Bitmap?) {
            updateTrusted(url)
            // The previous document is going away; a held button from it must
            // not leak into the new one.
            touchBridge.reset()
            mainFrameFailed = false
            loadGeneration++
            onPageChanged?.invoke(PageState.LOADING)
            // Inject early so the capture listeners exist before the SPA
            // starts; onPageFinished injects again as a fallback.
            injectBridge()
        }

        override fun onPageFinished(view: WebView?, url: String?) {
            updateTrusted(url)
            injectBridge()
            // An HTTP error still "finishes" with the host's error body on
            // screen; reporting READY here would hide the error panel.
            if (!mainFrameFailed) onPageChanged?.invoke(PageState.READY)
        }

        override fun shouldOverrideUrlLoading(
            view: WebView?,
            request: WebResourceRequest?,
        ): Boolean {
            val uri = request?.url ?: return false
            if (uri.scheme == "http" || uri.scheme == "https") {
                if (uri.host == allowedHost && uri.port == allowedPort) return false
                openExternal(uri)
                return true
            }
            if (uri.scheme == "intent") {
                try {
                    context.startActivity(
                        Intent.parseUri(uri.toString(), Intent.URI_INTENT_SCHEME),
                    )
                } catch (_: Exception) {
                    // Nothing handles the intent.
                }
                return true
            }
            openExternal(uri)
            return true
        }

        override fun onReceivedError(
            view: WebView?,
            request: WebResourceRequest?,
            error: WebResourceError?,
        ) {
            if (request?.isForMainFrame != true) return
            mainFrameFailed = true
            onPageChanged?.invoke(PageState.ERROR)
            // A refused connection or a TLS handshake never reaches
            // onReceivedHttpError, and the WebView only reports a terse
            // description. Probe the same URL on a worker thread, then name
            // the host setting that explains it.
            diagnoseLoadFailure(
                url = request.url?.toString(),
                errorCode = error?.errorCode ?: 0,
                detail = error?.description?.toString().orEmpty(),
            )
        }

        override fun onReceivedHttpError(
            view: WebView?,
            request: WebResourceRequest?,
            errorResponse: WebResourceResponse?,
        ) {
            if (request?.isForMainFrame != true) return
            mainFrameFailed = true
            onPageChanged?.invoke(PageState.ERROR)
            val status = errorResponse?.statusCode ?: 0
            // With remote web access off the core answers 403 with a JSON
            // `code` (for example web_client_disabled). The bare status is
            // useless to a phone user, so read the body off the main thread
            // and name the setting to change.
            diagnoseHttpError(request.url?.toString(), status)
        }
    }

    private inner class ShellChromeClient : WebChromeClient() {

        override fun onShowFileChooser(
            webView: WebView?,
            filePathCallback: ValueCallback<Array<Uri>>?,
            fileChooserParams: FileChooserParams?,
        ): Boolean {
            val callback = filePathCallback ?: return false
            val params = fileChooserParams ?: return false
            val handler = onFileChooser
            if (handler == null) {
                callback.onReceiveValue(null)
                return true
            }
            return handler(params, callback)
        }
    }

    /**
     * Receives the page's raw pointer stream and answers with the synthetic
     * events to dispatch. Calls arrive on WebView's JavaScript bridge thread;
     * the recogniser is synchronized because page teardown can reset it from
     * the UI thread.
     */
    private inner class TouchBridge {
        private val gestures = TouchGestures()
        private val lock = Any()

        @JavascriptInterface
        fun down(id: Int, x: Double, y: Double, now: Double): String =
            synchronized(lock) {
                format(gestures.down(id, x.toFloat(), y.toFloat(), now.toLong()))
            }

        @JavascriptInterface
        @Suppress("UNUSED_PARAMETER")
        fun move(id: Int, x: Double, y: Double, now: Double): String =
            synchronized(lock) {
                format(gestures.move(id, x.toFloat(), y.toFloat()))
            }

        @JavascriptInterface
        @Suppress("UNUSED_PARAMETER")
        fun up(id: Int, x: Double, y: Double, now: Double): String =
            synchronized(lock) {
                format(gestures.up(id, x.toFloat(), y.toFloat(), now.toLong()))
            }

        @JavascriptInterface
        @Suppress("UNUSED_PARAMETER")
        fun cancel(id: Int, x: Double, y: Double, now: Double): String =
            synchronized(lock) { format(gestures.cancel()) }

        @JavascriptInterface
        @Suppress("UNUSED_PARAMETER")
        fun longPress(id: Int, x: Double, y: Double, now: Double): String =
            synchronized(lock) {
                format(gestures.longPress(now.toLong()))
            }

        fun reset() {
            synchronized(lock) { gestures.reset() }
        }

        private fun format(actions: List<TouchAction>): String {
            if (actions.isEmpty()) return ""
            val out = StringBuilder()
            for (action in actions) {
                if (out.isNotEmpty()) out.append(';')
                when (action) {
                    is TouchAction.Move ->
                        out.append("m|").append(action.x).append('|').append(action.y)
                    is TouchAction.Click ->
                        out.append("c|").append(action.x).append('|').append(action.y)
                            .append('|').append(action.button)
                    is TouchAction.ButtonDown ->
                        out.append("d|").append(action.x).append('|').append(action.y)
                            .append('|').append(action.button)
                    is TouchAction.ButtonUp ->
                        out.append("u|").append(action.x).append('|').append(action.y)
                            .append('|').append(action.button)
                    is TouchAction.Wheel ->
                        out.append("w|").append(action.x).append('|').append(action.y)
                            .append('|').append(action.dx).append('|').append(action.dy)
                    is TouchAction.Control ->
                        out.append("k|").append(if (action.down) 1 else 0)
                }
            }
            return out.toString()
        }
    }

    private inner class DownloadBridge {

        @JavascriptInterface
        fun begin(name: String?, mime: String?): String? {
            if (!trustedPage) return null
            val type = mime?.takeIf { it.contains('/') } ?: "application/octet-stream"
            val sink = Downloads.open(context, Downloads.sanitizeName(name), type) ?: return null
            val id = nextDownloadId.incrementAndGet().toString()
            downloadSinks[id] = sink
            return id
        }

        @JavascriptInterface
        fun write(id: String?, base64: String?): Boolean {
            val sink = id?.let { downloadSinks[it] } ?: return false
            val bytes = try {
                Base64.decode(base64 ?: "", Base64.DEFAULT)
            } catch (t: Throwable) {
                return false
            }
            return sink.write(bytes)
        }

        @JavascriptInterface
        fun finish(id: String?) {
            val sink = id?.let { downloadSinks.remove(it) } ?: return
            val ok = sink.finish()
            mainHandler.post {
                Toast.makeText(
                    context,
                    if (ok) R.string.download_saved else R.string.download_failed,
                    Toast.LENGTH_SHORT,
                ).show()
            }
        }

        @JavascriptInterface
        fun abort(id: String?) {
            id?.let { downloadSinks.remove(it) }?.abort()
        }

        @JavascriptInterface
        fun failed(reason: String?) {
            Log.w(TAG, "blob download failed: $reason")
            mainHandler.post {
                Toast.makeText(context, R.string.download_failed, Toast.LENGTH_SHORT).show()
            }
        }
    }

    companion object {
        private const val TAG = "SessionView"

        /** Short enough that a dead host does not hold the retry UI forever. */
        private const val PROBE_TIMEOUT_MS = 3_000

        /** The host's error bodies are tiny; cap a misbehaving one. */
        private const val MAX_ERROR_BODY = 16 * 1024

        /**
         * Injected into every document.
         *
         * Everything is one IIFE with an idempotence guard because it is
         * evaluated from both onPageStarted and onPageFinished, and a reload
         * starts a fresh page context.
         *
         * The gestures themselves live in [TouchGestures]; this script only
         * recognises touches that start on the remote picture, forwards them
         * to `MoLinkTouch`, and synthesises the events the answer asks for.
         */
        private const val BRIDGE_JS = """
(function () {
  if (window.__molinkTouchpad) return;
  // Very old WebViews (before Pointer Events) keep the page's own touch
  // handling instead of swallowing touches the bridge cannot replay.
  if (typeof PointerEvent === 'undefined') return;
  var S = { installed: true };
  window.__molinkTouchpad = S;

  // React calls setPointerCapture on every pointerdown. A synthesised event
  // has no active pointer id, so Chromium throws and the rest of the handler
  // (notably the remote button press) would be skipped. Swallow only that.
  try {
    var setCapture = Element.prototype.setPointerCapture;
    Element.prototype.setPointerCapture = function (id) {
      try { return setCapture.call(this, id); } catch (e) { return undefined; }
    };
    var releaseCapture = Element.prototype.releasePointerCapture;
    Element.prototype.releasePointerCapture = function (id) {
      try { return releaseCapture.call(this, id); } catch (e) { return undefined; }
    };
  } catch (e) { /* WebView without the pointer API */ }

  function isSurface(el) {
    var node = el;
    while (node && node !== document.documentElement) {
      // Overlays laid over the picture (the mobile dock, call banner, drag
      // handles, any local form control) own their touches. Check this before
      // the surface match so a touch on a button is never turned into a
      // remote click.
      var tag = node.tagName;
      if (tag === 'BUTTON' || tag === 'INPUT' || tag === 'TEXTAREA' ||
          tag === 'SELECT' || node.isContentEditable ||
          (node.hasAttribute && node.hasAttribute('data-local-input')) ||
          (node.classList && node.classList.contains('cursor-move'))) {
        return null;
      }
      if (node.classList &&
          node.classList.contains('touch-none') &&
          node.classList.contains('select-none') &&
          node.classList.contains('outline-none')) {
        return node;
      }
      node = node.parentElement;
    }
    return null;
  }

  function pointer(type, x, y, buttons, button) {
    var event = new PointerEvent(type, {
      bubbles: true,
      cancelable: true,
      composed: true,
      view: window,
      pointerId: 1,
      pointerType: 'touch',
      isPrimary: true,
      clientX: x,
      clientY: y,
      screenX: x,
      screenY: y,
      button: button === undefined ? 0 : button,
      buttons: buttons,
      width: 1,
      height: 1,
      pressure: buttons > 0 ? 0.5 : 0
    });
    event.__molinkSynthetic = true;
    return event;
  }

  function wheel(x, y, dx, dy) {
    if (!surface) return;
    var event = new WheelEvent('wheel', {
      bubbles: true,
      cancelable: true,
      composed: true,
      clientX: x,
      clientY: y,
      screenX: x,
      screenY: y,
      deltaX: dx,
      deltaY: dy,
      deltaMode: 0
    });
    event.__molinkSynthetic = true;
    surface.dispatchEvent(event);
  }

  function sendPointer(type, x, y, buttons, button) {
    if (!surface || !surface.isConnected) return;
    surface.dispatchEvent(pointer(type, x, y, buttons, button));
  }

  function click(x, y, button) {
    sendPointer('pointermove', x, y, 0, 0);
    sendPointer('pointerdown', x, y, button === 2 ? 2 : 1, button);
    sendPointer('pointerup', x, y, 0, button);
  }

  function controlKey(type) {
    var event = new KeyboardEvent(type, {
      key: 'Control',
      code: 'ControlLeft',
      location: 1,
      bubbles: true,
      cancelable: true,
      composed: true,
      ctrlKey: type === 'keydown'
    });
    event.__molinkSynthetic = true;
    return event;
  }

  var ctrlHeld = false;

  function ctrlDown() {
    if (ctrlHeld) return;
    ctrlHeld = true;
    window.dispatchEvent(controlKey('keydown'));
  }

  function ctrlUp() {
    if (!ctrlHeld) return;
    ctrlHeld = false;
    window.dispatchEvent(controlKey('keyup'));
  }

  var surface = null;
  var active = new Set();
  var longPressTimer = null;

  function clearLongPress() {
    if (longPressTimer !== null) {
      clearTimeout(longPressTimer);
      longPressTimer = null;
    }
  }

  function call(name, id, x, y, now) {
    if (!window.MoLinkTouch) return '';
    try {
      return window.MoLinkTouch[name](id, x, y, now) || '';
    } catch (e) {
      return '';
    }
  }

  // "m|x|y;c|x|y|button;d|x|y|button;u|x|y|button;w|x|y|dx|dy;k|0|1"
  function applyActions(text) {
    if (!text || !surface) return;
    var list = text.split(';');
    for (var i = 0; i < list.length; i++) {
      if (!list[i]) continue;
      var f = list[i].split('|');
      switch (f[0]) {
        case 'm':
          sendPointer('pointermove', +f[1], +f[2], 0, 0);
          break;
        case 'c':
          click(+f[1], +f[2], +f[3]);
          break;
        case 'd':
          var b = +f[3];
          sendPointer('pointerdown', +f[1], +f[2], b === 2 ? 2 : 1, b);
          break;
        case 'u':
          sendPointer('pointerup', +f[1], +f[2], 0, +f[3]);
          break;
        case 'w':
          // The recogniser reports notches; the page turns a 100 px
          // pixel-mode delta into one notch.
          wheel(+f[1], +f[2], (+f[3]) * 100, (+f[4]) * 100);
          break;
        case 'k':
          if (+f[1]) ctrlDown(); else ctrlUp();
          break;
      }
    }
  }

  function down(event) {
    if (event.__molinkSynthetic || event.pointerType !== 'touch') return;
    // Without the Kotlin bridge the shell cannot replay the gesture; letting
    // the page see the raw touch beats swallowing it.
    if (!window.MoLinkTouch) return;
    var found = isSurface(event.target);
    if (!found) return;
    event.preventDefault();
    event.stopPropagation();
    if (event.stopImmediatePropagation) event.stopImmediatePropagation();

    if (active.size === 0) surface = found;
    active.add(event.pointerId);
    applyActions(call('down', event.pointerId | 0,
                       event.clientX, event.clientY, Date.now()));

    clearLongPress();
    if (active.size === 1) {
      // A second finger cancels the pending long press; the recogniser also
      // refuses to fire one when the finger moved meanwhile.
      longPressTimer = setTimeout(function () {
        longPressTimer = null;
        var actions = call('longPress', 0, 0, 0, Date.now());
        applyActions(actions);
        if (actions && navigator.vibrate) navigator.vibrate(12);
      }, 500);
    }
  }

  function move(event) {
    if (event.__molinkSynthetic || event.pointerType !== 'touch') return;
    if (!active.has(event.pointerId)) return;
    event.preventDefault();
    event.stopPropagation();
    if (event.stopImmediatePropagation) event.stopImmediatePropagation();
    applyActions(call('move', event.pointerId | 0,
                       event.clientX, event.clientY, Date.now()));
  }

  function up(event) {
    if (event.__molinkSynthetic || event.pointerType !== 'touch') return;
    if (!active.has(event.pointerId)) return;
    event.preventDefault();
    event.stopPropagation();
    if (event.stopImmediatePropagation) event.stopImmediatePropagation();
    active.delete(event.pointerId);
    applyActions(call('up', event.pointerId | 0,
                       event.clientX, event.clientY, Date.now()));
    if (active.size === 0) {
      clearLongPress();
      surface = null;
    }
  }

  function cancel(event) {
    if (event.__molinkSynthetic || event.pointerType !== 'touch') return;
    if (!active.has(event.pointerId)) return;
    event.preventDefault();
    event.stopPropagation();
    if (event.stopImmediatePropagation) event.stopImmediatePropagation();
    active.delete(event.pointerId);
    applyActions(call('cancel', event.pointerId | 0,
                       event.clientX, event.clientY, Date.now()));
    if (active.size === 0) {
      clearLongPress();
      surface = null;
    }
  }

  // Capture phase: the shell owns touches over the remote picture before the
  // page's React handlers see them. Everything outside the picture is left
  // alone so toolbars, dialogs and the login form keep normal touch input.
  window.addEventListener('pointerdown', down, true);
  window.addEventListener('pointermove', move, true);
  window.addEventListener('pointerup', up, true);
  window.addEventListener('pointercancel', cancel, true);

  // The picture already has touch-action: none; preventing the touch sequence
  // also suppresses the native long-press menu and text selection.
  window.addEventListener('touchstart', function (event) {
    if (isSurface(event.target)) event.preventDefault();
  }, { capture: true, passive: false });
  window.addEventListener('touchmove', function (event) {
    if (isSurface(event.target)) event.preventDefault();
  }, { capture: true, passive: false });
  window.addEventListener('contextmenu', function (event) {
    if (isSurface(event.target)) event.preventDefault();
  }, true);

  // Blob URLs are renderer-local; DownloadManager cannot fetch them. Remember
  // the anchor's suggested file name, then stream the blob to the native
  // bridge in chunks from __molinkSaveBlob below.
  var blobNames = new Map();
  window.addEventListener('click', function (event) {
    var node = event.target;
    while (node && node !== document) {
      if (node.tagName === 'A' && node.hasAttribute &&
          node.hasAttribute('download')) {
        var href = node.href || '';
        if (href.indexOf('blob:') === 0) {
          blobNames.set(href, node.getAttribute('download') || '');
        }
        break;
      }
      node = node.parentElement;
    }
  }, true);

  window.__molinkSaveBlob = function (url, fallbackName, mime) {
    var name = blobNames.get(url) || fallbackName || 'download';
    blobNames.delete(url);
    fetch(url).then(function (response) {
      return response.blob();
    }).then(function (blob) {
      var reader = new FileReader();
      reader.onload = function () {
        var bytes = new Uint8Array(reader.result);
        var id = window.MoLinkDownload
          ? window.MoLinkDownload.begin(name, mime || blob.type ||
              'application/octet-stream')
          : null;
        if (!id) {
          if (window.MoLinkDownload) window.MoLinkDownload.failed('begin');
          return;
        }
        var step = 192 * 1024;
        function next(offset) {
          if (offset >= bytes.length) {
            window.MoLinkDownload.finish(id);
            return;
          }
          var end = Math.min(offset + step, bytes.length);
          var binary = '';
          for (var i = offset; i < end; i++) {
            binary += String.fromCharCode(bytes[i]);
          }
          if (!window.MoLinkDownload.write(id, btoa(binary))) {
            window.MoLinkDownload.abort(id);
            return;
          }
          setTimeout(function () { next(end); }, 0);
        }
        next(0);
      };
      reader.readAsArrayBuffer(blob);
    }).catch(function () {
      if (window.MoLinkDownload) window.MoLinkDownload.failed('fetch');
    });
    return true;
  };

  window.__molinkFocusKeyboard = function () {
    var input = document.querySelector('input[data-remote-ime="true"]') ||
                document.querySelector('textarea[data-remote-ime="true"]');
    if (!input) return false;
    input.focus();
    return true;
  };
})();
"""
    }
}
