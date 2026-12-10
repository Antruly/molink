package com.molink.remote

/**
 * Stream quality the session toolbar shows: the remote picture's resolution
 * and the wire bitrate.
 *
 * The page does not hand these to the shell yet, so [SessionView] reads them
 * from the live document (canvas size, stats watermark). A missing field is
 * normal (before the first frame, on a page without the watermark) and is
 * shown as [UNKNOWN] instead of a wrong number.
 *
 * The probe format is a plain `width|height|kbps` string rather than JSON so
 * parsing stays free of Android types and is unit-tested on the JVM.
 */
data class SessionStats(
    val width: Int? = null,
    val height: Int? = null,
    val bitrateKbps: Int? = null,
) {

    fun resolutionLabel(): String =
        if (width != null && height != null && width > 0 && height > 0) {
            "${width}×$height"
        } else {
            UNKNOWN
        }

    fun bitrateLabel(): String =
        if (bitrateKbps != null && bitrateKbps > 0) {
            "$bitrateKbps kbps"
        } else {
            "$UNKNOWN kbps"
        }

    /** What the toolbar's single line shows. */
    fun label(): String = "${bitrateLabel()} · ${resolutionLabel()}"

    companion object {
        const val UNKNOWN = "--"

        private const val FIELD_COUNT = 3

        /**
         * Parses the value [SessionView]'s stats script returned.
         *
         * `evaluateJavascript` hands back a JSON-encoded string, so the
         * surrounding quotes are stripped first. Empty, `null` and malformed
         * answers all mean "no reading": the toolbar keeps showing [UNKNOWN]
         * rather than inventing a size.
         */
        fun fromProbe(raw: String?): SessionStats? {
            val text = raw
                ?.trim()
                ?.removeSurrounding("\"")
                ?.trim()
                ?.takeIf { it.isNotEmpty() && it != "null" }
                ?: return null
            val parts = text.split('|')
            if (parts.size != FIELD_COUNT) return null

            val width = parts[0].trim().toIntOrNull() ?: return null
            val height = parts[1].trim().toIntOrNull() ?: return null
            if (width <= 0 || height <= 0) return null
            val bitrate = parts[2].trim().toIntOrNull()?.takeIf { it > 0 }
            return SessionStats(width, height, bitrate)
        }
    }
}
