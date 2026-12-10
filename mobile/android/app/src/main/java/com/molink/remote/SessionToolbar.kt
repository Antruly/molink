package com.molink.remote

import android.content.Context
import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.StateListDrawable
import android.util.AttributeSet
import android.util.TypedValue
import android.view.Gravity
import android.view.View
import android.widget.Button
import android.widget.LinearLayout
import android.widget.TextView

/**
 * The in-session toolbar: leave the session, switch view-only, and read the
 * live bitrate/resolution. It floats over the picture and can be collapsed to
 * a single small button, so it never takes a row away from the stream.
 *
 * Layout is built in code because the picture container is populated in
 * `MainActivity` (the WebView is added at index 0 by hand). Text is chosen by
 * the app locale rather than `res/values` because this change is confined to
 * the Kotlin sources; the wording mirrors the existing zh/en resources.
 *
 * Every button has an explicit `contentDescription`; the view-only description
 * carries the current state, because a toggle's label alone does not tell a
 * TalkBack user what pressing it will do.
 */
class SessionToolbar @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
) : LinearLayout(context, attrs) {

    /** Leaves the session (`finish()` stops the foreground service). */
    var onDisconnect: (() -> Unit)? = null

    /** The view-only switch changed; the activity applies it to the WebView. */
    var onViewOnlyChanged: ((Boolean) -> Unit)? = null

    private val chinese = prefersChinese(context)

    private val expandedPanel: LinearLayout
    private val collapsedButton: Button
    private val viewOnlyButton: Button
    private val statsLabel: TextView

    private var viewOnly = false

    init {
        orientation = VERTICAL
        background = rounded(
            fill = Color.argb(0xD9, 0x0B, 0x10, 0x12),
            radiusDp = 12,
        )
        setPadding(dp(6), dp(6), dp(6), dp(6))
        isClickable = false

        expandedPanel = LinearLayout(context).apply {
            orientation = VERTICAL
        }

        val actions = LinearLayout(context).apply {
            orientation = HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }

        val disconnect = toolbarButton(
            label = if (chinese) "← 断开" else "← Disconnect",
            description = if (chinese) "断开连接并返回" else "Disconnect and go back",
        ).apply {
            tag = TAG_DISCONNECT
            setOnClickListener { onDisconnect?.invoke() }
        }
        actions.addView(disconnect)

        viewOnlyButton = toolbarButton(label = "", description = "").apply {
            tag = TAG_VIEW_ONLY
            setOnClickListener { setViewOnly(!viewOnly, notify = true) }
        }
        actions.addView(viewOnlyButton, marginStartParams(dp(6)))

        val collapse = toolbarButton(
            label = if (chinese) "收起" else "Hide",
            description = if (chinese) "收起会话工具栏" else "Hide the session toolbar",
        ).apply {
            tag = TAG_COLLAPSE
            setOnClickListener { setCollapsed(true) }
        }
        actions.addView(collapse, marginStartParams(dp(6)))
        expandedPanel.addView(actions)

        statsLabel = TextView(context).apply {
            setTextColor(Color.argb(0xE6, 0xE6, 0xEF, 0xED))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            typeface = android.graphics.Typeface.MONOSPACE
            maxLines = 1
            ellipsize = android.text.TextUtils.TruncateAt.END
            setPadding(dp(8), dp(2), dp(8), dp(2))
        }
        expandedPanel.addView(statsLabel)
        addView(expandedPanel)

        collapsedButton = toolbarButton(
            label = if (chinese) "工具" else "Tools",
            description = if (chinese) "展开会话工具栏" else "Show the session toolbar",
        ).apply {
            tag = TAG_EXPAND
            setOnClickListener { setCollapsed(false) }
        }
        addView(collapsedButton)

        setStats(null)
        setViewOnly(false, notify = false)
        setCollapsed(false)
    }

    /** Renders a new reading; `null` means "no reading yet" (`--`). */
    fun setStats(stats: SessionStats?) {
        val bitrate = stats?.bitrateLabel() ?: "-- kbps"
        val resolution = stats?.resolutionLabel() ?: SessionStats.UNKNOWN
        statsLabel.text = if (chinese) {
            "码率 $bitrate · 分辨率 $resolution"
        } else {
            "Bitrate $bitrate · $resolution"
        }
        statsLabel.contentDescription = statsLabel.text
    }

    /**
     * Reflects the view-only state. [notify] is false when the activity is
     * syncing the switch after a session reset, true when the user pressed it.
     */
    fun setViewOnly(on: Boolean, notify: Boolean = false) {
        val changed = viewOnly != on
        viewOnly = on
        val label = when {
            chinese && on -> "✓ 只看"
            chinese -> "只看"
            on -> "View only ✓"
            else -> "View only"
        }
        val description = when {
            chinese && on -> "只看不控，已开启，点按恢复控制"
            chinese -> "只看不控，已关闭，点按切换为只看"
            on -> "View only, on. Tap to allow control"
            else -> "View only, off. Tap to disable control"
        }
        viewOnlyButton.text = label
        viewOnlyButton.isSelected = on
        viewOnlyButton.contentDescription = description
        viewOnlyButton.background = if (on) {
            rounded(fill = Color.argb(0xFF, 0x2B, 0xB8, 0xA8), radiusDp = 8)
        } else {
            buttonBackground()
        }
        if (notify && changed) onViewOnlyChanged?.invoke(on)
    }

    fun isViewOnly(): Boolean = viewOnly

    /** The rendered stats line; exposed for the UI test. */
    fun statsSummary(): CharSequence = statsLabel.text

    private fun setCollapsed(collapsed: Boolean) {
        expandedPanel.visibility = if (collapsed) View.GONE else View.VISIBLE
        collapsedButton.visibility = if (collapsed) View.VISIBLE else View.GONE
    }

    private fun toolbarButton(label: String, description: String): Button =
        Button(context).apply {
            text = label
            contentDescription = description
            isAllCaps = false
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
            setTextColor(Color.WHITE)
            minWidth = 0
            minimumWidth = 0
            minHeight = dp(40)
            minimumHeight = dp(40)
            setPadding(dp(10), 0, dp(10), 0)
            background = buttonBackground()
            // The strip sits over the picture; do not steal its touches
            // outside the buttons themselves.
            isFocusable = true
            isClickable = true
        }

    private fun buttonBackground(): StateListDrawable =
        StateListDrawable().apply {
            addState(
                intArrayOf(android.R.attr.state_pressed),
                rounded(fill = Color.argb(0x59, 0xFF, 0xFF, 0xFF), radiusDp = 8),
            )
            addState(
                intArrayOf(),
                rounded(fill = Color.argb(0x26, 0xFF, 0xFF, 0xFF), radiusDp = 8),
            )
        }

    private fun rounded(fill: Int, radiusDp: Int): GradientDrawable =
        GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            setColor(fill)
            cornerRadius = dp(radiusDp).toFloat()
        }

    private fun marginStartParams(margin: Int): LinearLayout.LayoutParams =
        LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT,
            LinearLayout.LayoutParams.WRAP_CONTENT,
        ).apply { marginStart = margin }

    private fun dp(value: Int): Int = (value * resources.displayMetrics.density).toInt()

    private fun prefersChinese(context: Context): Boolean {
        // minSdk 24 always has LocaleList, which is the non-deprecated path.
        val locales: android.os.LocaleList = context.resources.configuration.locales
        if (locales.isEmpty) return false
        return locales[0].language.startsWith("zh")
    }

    companion object {
        /** Tags are how the instrumentation test reaches the buttons. */
        const val TAG_DISCONNECT = "session_disconnect"
        const val TAG_VIEW_ONLY = "session_view_only"
        const val TAG_COLLAPSE = "session_collapse"
        const val TAG_EXPAND = "session_expand"
    }
}
