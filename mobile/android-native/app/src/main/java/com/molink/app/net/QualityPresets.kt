package com.molink.app.net

import org.json.JSONObject

/// The network the session is currently riding on, as far as quality policy
/// cares. Wi-Fi and Ethernet are unmetered and fast; cellular is metered and
/// gets a lower ceiling; `NONE` means there is no usable network yet.
enum class NetworkKind(val label: String) {
    WIFI("Wi-Fi"),
    ETHERNET("以太网"),
    CELLULAR("移动网络"),
    OTHER("其他网络"),
    NONE("无网络"),
}

/// One picker row. `AUTO` is the only tier whose plan depends on the network;
/// the rest are the host's own fixed plans, sent with every field resolved so
/// an older core still applies exactly what the phone asked for.
enum class QualityTier(val wire: String, val label: String, val hint: String) {
    AUTO("auto", "自动", "按网络选择，切换网络会重新调整"),
    SMOOTH("smooth", "流畅", "24 fps，6 Mbps 上限，动作优先"),
    BALANCED("balanced", "均衡", "30 fps，日常使用"),
    HD("hd", "高清", "45 fps，画面更清晰，更吃带宽"),
    TRUECOLOR("truecolor", "无损", "像素完全一致，仅适合静态画面"),
    TURBO("turbo", "极速", "10 fps，灰度，流量最小"),
    ;

    companion object {
        fun fromWire(value: String?): QualityTier? = entries.firstOrNull { it.wire == value }
    }
}

/// The exact `session-preset` payload the viewer sends. Mirrors the desktop
/// web client's `presetMessage` so the host resolves the same tier whether the
/// viewer is a browser or this app.
data class PresetPlan(
    val preset: String,
    val fps: Int,
    val quality: Int,
    val bitrateKbps: Int,
    val rateMode: String,
    val format: String,
    val chroma: String,
    val codec: String = "auto",
) {
    fun toJson(): JSONObject = JSONObject()
        .put("type", "session-preset")
        .put("preset", preset)
        .put("fps", fps)
        .put("quality", quality)
        .put("bitrate_kbps", bitrateKbps)
        .put("rate_mode", rateMode)
        .put("format", format)
        .put("chroma", chroma)
        .put("codec", codec)
}

/// The plan for a tier on a network. `auto` is resolved here, not on the host:
/// the phone knows whether it is on Wi-Fi or cellular, and the host would
/// otherwise apply one global automatic policy to every viewer.
///
/// The cellular plan is `custom` rather than the named `smooth` tier because
/// smooth's 6 Mbps ceiling is a LAN number; 24 fps at 2.5 Mbps CBR keeps a
/// remote desktop usable on a phone plan without burning it.
fun planFor(tier: QualityTier, network: NetworkKind): PresetPlan = when (tier) {
    QualityTier.AUTO -> when (network) {
        NetworkKind.WIFI, NetworkKind.ETHERNET ->
            PresetPlan("hd", 45, 0, 0, "auto", "preset", "420")
        NetworkKind.CELLULAR ->
            PresetPlan("custom", 24, 0, 2500, "cbr", "preset", "420")
        NetworkKind.OTHER, NetworkKind.NONE ->
            PresetPlan("balanced", 30, 0, 0, "auto", "preset", "420")
    }
    QualityTier.TURBO -> PresetPlan("turbo", 10, 0, 2500, "auto", "preset", "gray")
    QualityTier.SMOOTH -> PresetPlan("smooth", 24, 0, 6000, "auto", "preset", "420")
    QualityTier.BALANCED -> PresetPlan("balanced", 30, 0, 0, "auto", "preset", "420")
    QualityTier.HD -> PresetPlan("hd", 45, 0, 0, "auto", "preset", "420")
    // Truecolour is the pixel-exact tile path: BGRA at 4:4:4, no video stream.
    QualityTier.TRUECOLOR -> PresetPlan("truecolor", 18, 0, 0, "cq", "bgra", "444")
}

/// A preset acknowledgement only says the host accepted the plan; its encoder
/// may still be restarting (the ack can be sent before the switch finishes).
/// When the plan moves this viewer back from the pixel-exact tile path onto a
/// video stream, the decoder holds the old tile picture until a fresh chain
/// starts. Asking for a keyframe at the ack is cheap: a host without an encoder
/// yet defers the ask to its next keyframe, and a host that has one answers at
/// once instead of leaving the phone on a still picture for a whole GOP. A
/// hidden session has already turned its lease off, and returning to the page
/// asks with its new surface, so it is left alone here.
fun presetNeedsKeyframe(
    format: String,
    onStreamPath: Boolean,
    hasPicture: Boolean,
    watching: Boolean,
): Boolean = watching && format != "bgra" && !onStreamPath && hasPicture

/// What the host reported in its `session-preset` acknowledgement. It is an
/// observation, not a command: the picker keeps showing the user's tier and
/// this line shows what the encoder actually runs.
data class AppliedPreset(
    val preset: String,
    val fps: Int,
    val quality: String,
    val format: String,
    val chroma: String,
    val codec: String,
)

/// Everything the quality panel reads.
data class QualityState(
    val tier: QualityTier = QualityTier.AUTO,
    val network: NetworkKind = NetworkKind.NONE,
    val applied: AppliedPreset? = null,
    /// The last preset error the host sent (`bad_preset`), cleared by the next
    /// successful acknowledgement.
    val error: String? = null,
)

/// Per-host quality choice, kept beside the recent hosts. The tier is a user
/// preference, not a credential, so it is safe to persist; the applied values
/// are not stored because they belong to a live session.
class QualityStore(context: android.content.Context) {
    private val prefs = context.getSharedPreferences(PREFS, android.content.Context.MODE_PRIVATE)

    fun tier(address: String): QualityTier =
        QualityTier.fromWire(prefs.getString(key(address), null)) ?: QualityTier.AUTO

    fun saveTier(address: String, tier: QualityTier) {
        prefs.edit().putString(key(address), tier.wire).apply()
    }

    private fun key(address: String) = "tier:" + address.trim().lowercase()

    private companion object {
        const val PREFS = "quality"
    }
}
