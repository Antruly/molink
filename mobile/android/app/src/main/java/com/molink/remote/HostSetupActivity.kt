package com.molink.remote

import android.content.Intent
import android.os.Bundle
import android.view.View
import android.view.inputmethod.EditorInfo
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity

/**
 * Launcher screen: one address field, one verification-code field. The code
 * is passed to [MainActivity] and filled into the host's login form there.
 *
 * A per-launch client token (only relevant when the host gates its loopback
 * UI) can be supplied to this activity with an intent extra; the setup UI has
 * no field for it because a remote phone normally connects without one.
 */
class HostSetupActivity : AppCompatActivity() {

    private lateinit var addressField: EditText
    private lateinit var codeField: EditText
    private lateinit var errorText: TextView
    private lateinit var lookupStatus: TextView
    private lateinit var connectButton: Button
    private lateinit var updateStatus: TextView
    private lateinit var updateButton: Button
    private lateinit var recentTitle: TextView
    private lateinit var recentHint: TextView
    private lateinit var recentList: LinearLayout
    private lateinit var recentStore: RecentHostStore
    private lateinit var directoryLookup: DirectoryLookup
    private var clientToken: String? = null
    private var pendingUpdate: Updater.Release? = null
    private var awaitingInstallPermission = false

    /** True while the directory lookup runs; Connect is disabled meanwhile. */
    private var lookingUp = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_host_setup)

        addressField = findViewById(R.id.input_address)
        codeField = findViewById(R.id.input_code)
        errorText = findViewById(R.id.text_error)
        lookupStatus = findViewById(R.id.text_lookup_status)
        connectButton = findViewById(R.id.button_connect)
        updateStatus = findViewById(R.id.text_update_status)
        updateButton = findViewById(R.id.button_update)
        recentTitle = findViewById(R.id.text_recent_title)
        recentHint = findViewById(R.id.text_recent_hint)
        recentList = findViewById(R.id.recent_hosts)
        recentStore = RecentHostStore(this)
        // The directory defaults to the public one; a test build can point the
        // app elsewhere with `adb shell am start ... -e directory <url>`.
        val directory = intent.getStringExtra(EXTRA_DIRECTORY)
            ?.trim()
            ?.takeIf { it.isNotEmpty() }
            ?: DirectoryLookup.DEFAULT_DIRECTORY
        directoryLookup = DirectoryLookup(directory)
        updateStatus.text = getString(R.string.update_current, BuildConfig.VERSION_NAME)
        updateButton.setOnClickListener { onUpdateButton() }

        val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
        addressField.setText(initialAddress(prefs.getString(KEY_ADDRESS, null)))
        codeField.setText(intent.getStringExtra(MainActivity.EXTRA_CODE).orEmpty())
        clientToken = intent.getStringExtra(MainActivity.EXTRA_CLIENT_TOKEN)
            ?.trim()
            ?.takeIf { it.isNotEmpty() }
        renderRecentHosts()

        connectButton.setOnClickListener { connect() }
        addressField.setOnEditorActionListener { _, actionId, _ ->
            if (actionId == EditorInfo.IME_ACTION_NEXT) {
                codeField.requestFocus()
                true
            } else {
                false
            }
        }
        codeField.setOnEditorActionListener { _, actionId, _ ->
            if (actionId == EditorInfo.IME_ACTION_GO) {
                connect()
                true
            } else {
                false
            }
        }
        addressField.setOnFocusChangeListener { _, focused ->
            if (focused) addressField.error = null
        }
        codeField.setOnFocusChangeListener { _, focused ->
            if (focused) errorText.visibility = View.GONE
        }
    }

    private fun initialAddress(saved: String?): String {
        val host = intent.getStringExtra(MainActivity.EXTRA_HOST)
        val port = intent.getIntExtra(MainActivity.EXTRA_PORT, 0)
        if (!host.isNullOrBlank() && port in 1..65535) {
            return if (host.contains(':')) "[$host]:$port" else "$host:$port"
        }
        return saved.orEmpty()
    }

    override fun onResume() {
        super.onResume()
        // The list may have been reordered by a session that just started or
        // by a row removed elsewhere; it is cheap to rebuild.
        renderRecentHosts()
        val release = pendingUpdate ?: return
        // The user may have just granted "install unknown apps"; continue the
        // download they asked for instead of making them tap again.
        if (awaitingInstallPermission && Updater.canInstallPackages(this)) {
            awaitingInstallPermission = false
            startUpdateDownload(release)
        }
    }

    private fun onUpdateButton() {
        pendingUpdate?.let {
            startUpdateDownload(it)
            return
        }
        updateButton.isEnabled = false
        updateStatus.setText(R.string.update_checking)
        Updater.check(this, BuildConfig.VERSION_NAME) { result ->
            runOnUiThread {
                if (isFinishing) return@runOnUiThread
                updateButton.isEnabled = true
                when (result) {
                    is Updater.CheckResult.Newer -> {
                        pendingUpdate = result.release
                        updateStatus.text = getString(
                            R.string.update_available,
                            result.release.version,
                            formatSize(result.release.size),
                        )
                        updateButton.setText(R.string.update_download_install)
                    }
                    Updater.CheckResult.Current -> {
                        updateStatus.setText(R.string.update_up_to_date)
                        updateButton.setText(R.string.update_check)
                    }
                    is Updater.CheckResult.Failed -> {
                        updateStatus.text = result.message
                        updateButton.setText(R.string.update_check)
                    }
                }
            }
        }
    }

    private fun startUpdateDownload(release: Updater.Release) {
        if (!Updater.canInstallPackages(this)) {
            awaitingInstallPermission = true
            updateStatus.setText(R.string.update_install_permission)
            Updater.openInstallSettings(this)
            return
        }
        awaitingInstallPermission = false
        Updater.downloadAndInstall(this, release)
        updateStatus.setText(R.string.update_download_started)
        updateButton.setText(R.string.update_download_install)
    }

    private fun formatSize(bytes: Long): String {
        if (bytes <= 0) return ""
        val mb = bytes / (1024.0 * 1024.0)
        return if (mb >= 1) String.format("%.1f MB", mb) else "${bytes / 1024} KB"
    }

    private fun renderRecentHosts() {
        val entries = recentStore.load()
        recentList.removeAllViews()
        val visible = if (entries.isEmpty()) View.GONE else View.VISIBLE
        recentTitle.visibility = visible
        recentHint.visibility = visible
        recentList.visibility = visible
        for (entry in entries) {
            val row = layoutInflater.inflate(R.layout.recent_host_row, recentList, false)
            // One line: "设备名 · host:port", or the address alone when the
            // host never told us its name.
            row.findViewById<TextView>(R.id.text_recent_name).text =
                RecentHosts.displayLine(entry)
            row.findViewById<TextView>(R.id.text_recent_address).visibility = View.GONE
            row.setOnClickListener {
                addressField.setText(entry.authority)
                addressField.setSelection(addressField.text.length)
                codeField.requestFocus()
            }
            row.setOnLongClickListener {
                // Only the address is stored, so deleting a row cannot leave
                // a credential behind.
                recentStore.remove(entry.authority)
                renderRecentHosts()
                Toast.makeText(
                    this,
                    getString(R.string.recent_host_removed, entry.authority),
                    Toast.LENGTH_SHORT,
                ).show()
                true
            }
            recentList.addView(row)
        }
    }

    private fun connect() {
        if (lookingUp) return
        val raw = addressField.text.toString()
        // A bare ID with no dot/colon is resolved through the directory first;
        // everything else keeps the existing address behaviour untouched.
        if (DeviceId.looksLikeId(raw)) {
            connectById(raw.trim())
            return
        }
        val target = HostTarget.parse(raw)
        if (target == null) {
            if (HostTarget.hasInvalidPort(raw)) {
                errorText.text = getString(R.string.setup_error_port)
                errorText.visibility = View.VISIBLE
            } else {
                addressField.error = getString(R.string.setup_error_address)
            }
            return
        }
        startSession(target)

        val intent = Intent(this, MainActivity::class.java).apply {
            putExtra(MainActivity.EXTRA_HOST, target.host)
            putExtra(MainActivity.EXTRA_PORT, target.port)
            putExtra(MainActivity.EXTRA_CODE, codeField.text.toString().trim())
            clientToken?.let { putExtra(MainActivity.EXTRA_CLIENT_TOKEN, it) }
        }
        startActivity(intent)
    }

    /**
     * Looks the ID up off the main thread, then continues through exactly the
     * same path as a typed address.
     */
    private fun connectById(id: String) {
        lookingUp = true
        connectButton.isEnabled = false
        addressField.error = null
        errorText.visibility = View.GONE
        lookupStatus.setText(R.string.directory_looking_up)
        lookupStatus.visibility = View.VISIBLE

        Thread {
            val result = directoryLookup.lookup(id)
            runOnUiThread {
                if (isFinishing || isDestroyed) return@runOnUiThread
                lookingUp = false
                connectButton.isEnabled = true
                lookupStatus.visibility = View.GONE
                when (result) {
                    is DirectoryLookup.Result.Found -> {
                        val target = HostTarget(result.host, result.port)
                        startSession(target, id)
                        startActivity(
                            Intent(this, MainActivity::class.java).apply {
                                putExtra(MainActivity.EXTRA_HOST, target.host)
                                putExtra(MainActivity.EXTRA_PORT, target.port)
                                putExtra(MainActivity.EXTRA_CODE, codeField.text.toString().trim())
                                clientToken?.let { putExtra(MainActivity.EXTRA_CLIENT_TOKEN, it) }
                            },
                        )
                    }
                    else -> {
                        errorText.text = when (result) {
                            is DirectoryLookup.Result.Failed -> getString(
                                R.string.directory_unavailable,
                                result.detail,
                            )
                            else -> getString(directoryLookup.messageRes(result))
                        }
                        errorText.visibility = View.VISIBLE
                    }
                }
            }
        }.apply { isDaemon = true }.start()
    }

    /** Persists and records the target, shared by the address and ID paths. */
    private fun startSession(target: HostTarget, deviceId: String = "") {
        errorText.visibility = View.GONE
        addressField.error = null

        getSharedPreferences(PREFS, MODE_PRIVATE)
            .edit()
            .putString(KEY_ADDRESS, target.authority)
            .apply()
        // The verification code never reaches this list, or any disk. The raw
        // ID is kept alongside the address so an ID connection stays
        // recognisable after the host reports its name.
        recentStore.record(target, deviceId = deviceId)
        renderRecentHosts()
    }

    companion object {
        private const val PREFS = "molink.android"
        private const val KEY_ADDRESS = "last_address"

        /**
         * Optional directory-server override, e.g.
         * `adb shell am start -n com.molink.remote/.HostSetupActivity \
         *   -e directory http://192.168.2.110:9000`.
         */
        const val EXTRA_DIRECTORY = "directory"
    }
}
