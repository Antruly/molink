package com.molink.app.ui

import android.Manifest
import android.content.Context
import android.content.pm.PackageManager
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.net.Uri
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.PickVisualMediaRequest
import androidx.activity.result.contract.ActivityResultContracts
import androidx.camera.core.CameraSelector
import androidx.camera.core.ImageAnalysis
import androidx.camera.core.ImageProxy
import androidx.camera.core.Preview
import androidx.camera.lifecycle.ProcessCameraProvider
import androidx.camera.view.PreviewView
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.displayCutoutPadding
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.QrCodeScanner
import androidx.compose.material3.Button
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalLifecycleOwner
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.core.content.ContextCompat
import com.google.zxing.BinaryBitmap
import com.google.zxing.DecodeHintType
import com.google.zxing.MultiFormatReader
import com.google.zxing.NotFoundException
import com.google.zxing.RGBLuminanceSource
import com.google.zxing.common.HybridBinarizer
import com.molink.app.net.DeviceId
import com.molink.app.net.ScanPayload
import com.molink.app.net.ScanTarget
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

private const val TAG = "MolinkScan"

/// Scanning a connection code shown on the host's home page.
///
/// The page has three states: live camera (with a frame guide), the card that
/// explains a refused permission, and the parsed result. The result is never
/// dialled without a tap: a code is a picture, and the user should see which
/// host it names before a socket opens.
///
/// Picking a screenshot is not a fallback for a broken camera -- it is the way
/// to scan a code that is already on this phone (a screenshot sent by someone,
/// or the host page opened in the phone's browser). It also needs no
/// permission, so the page still works when the camera is refused.
@Composable
fun QrScannerScreen(onClose: () -> Unit, onConnect: (ScanTarget) -> Unit) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    var granted by remember { mutableStateOf(hasCamera(context)) }
    var target by remember { mutableStateOf<ScanTarget?>(null) }
    var notice by remember { mutableStateOf<String?>(null) }
    var reading by remember { mutableStateOf(false) }
    val galleryReader = remember { newReader() }

    val permission = rememberLauncherForActivityResult(
        ActivityResultContracts.RequestPermission(),
    ) { allowed ->
        granted = allowed
        if (!allowed) notice = "相机权限未开启。仍可「从相册选择」二维码截图。"
    }
    // Ask as soon as the page opens: the live frame is the point of the page.
    LaunchedEffect(Unit) {
        if (!granted) permission.launch(Manifest.permission.CAMERA)
    }

    val pick = rememberLauncherForActivityResult(
        ActivityResultContracts.PickVisualMedia(),
    ) { uri ->
        if (uri == null) return@rememberLauncherForActivityResult
        reading = true
        notice = null
        android.util.Log.i(TAG, "image picked uri=$uri")
        scope.launch {
            val text = withContext(Dispatchers.IO) {
                runCatching { decodeImage(context, uri, galleryReader) }
                    .onFailure { android.util.Log.w(TAG, "image decode failed uri=$uri", it) }
                    .getOrNull()
            }
            reading = false
            android.util.Log.i(TAG, "image result text=${text?.take(80)}")
            when {
                text == null -> notice = "这张图片里没有找到二维码，换一张清晰的截图试试。"
                else -> {
                    val parsed = ScanPayload.parse(text)
                    android.util.Log.i(TAG, "image decoded=${text.take(120)} parsed=${parsed != null}")
                    if (parsed == null) {
                        notice = "识别到二维码，但它不是 moLink 的连接码。"
                    } else {
                        target = parsed
                    }
                }
            }
        }
    }

    BackHandler {
        if (target != null) {
            target = null
            notice = null
        } else {
            onClose()
        }
    }

    Surface(color = Color(0xFF151D2B), modifier = Modifier.fillMaxSize()) {
        Column(
            modifier = Modifier
                .fillMaxSize()
                .statusBarsPadding()
                .navigationBarsPadding()
                .displayCutoutPadding()
                .padding(horizontal = 18.dp, vertical = 10.dp),
        ) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Column(Modifier.weight(1f)) {
                    Text("扫码连接", fontSize = 20.sp, color = Color(0xFFEEF3FA))
                    Text(
                        "扫描电脑端「扫码连接」里的二维码",
                        fontSize = 12.sp,
                        color = Color(0xFFA8B5C7),
                    )
                }
                IconButton(onClick = onClose, modifier = Modifier.size(40.dp)) {
                    Icon(Icons.Filled.Close, contentDescription = "关闭", tint = Color(0xFFA8B5C7))
                }
            }

            Spacer(Modifier.height(14.dp))

            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .weight(1f),
                contentAlignment = Alignment.Center,
            ) {
                when {
                    target != null -> ResultCard(
                        target = target!!,
                        onRetry = {
                            target = null
                            notice = null
                        },
                        onConnect = { onConnect(target!!) },
                    )

                    !granted -> PermissionCard(
                        onRequest = { permission.launch(Manifest.permission.CAMERA) },
                        onPick = {
                            pick.launch(
                                PickVisualMediaRequest(ActivityResultContracts.PickVisualMedia.ImageOnly),
                            )
                        },
                    )

                    else -> CameraPane(
                        onDecoded = { text ->
                            if (target == null) {
                                val parsed = ScanPayload.parse(text)
                                android.util.Log.i(
                                    TAG,
                                    "camera decoded=${text.take(120)} parsed=${parsed != null}",
                                )
                                if (parsed != null) {
                                    target = parsed
                                    notice = null
                                } else {
                                    notice = "识别到二维码，但它不是 moLink 的连接码。"
                                }
                            }
                        },
                        onUnavailable = { reason ->
                            notice = "相机不可用（$reason）。可用「从相册选择」二维码截图。"
                        },
                    )
                }
            }

            Spacer(Modifier.height(12.dp))

            notice?.let { text ->
                Text(
                    text,
                    fontSize = 12.sp,
                    color = Color(0xFFFFC66D),
                    modifier = Modifier.padding(bottom = 8.dp),
                )
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(10.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                OutlinedButton(
                    onClick = {
                        pick.launch(
                            PickVisualMediaRequest(ActivityResultContracts.PickVisualMedia.ImageOnly),
                        )
                    },
                    enabled = !reading,
                    modifier = Modifier.weight(1f).height(46.dp),
                    shape = RoundedCornerShape(50),
                ) {
                    if (reading) {
                        CircularProgressIndicator(
                            modifier = Modifier.size(16.dp),
                            strokeWidth = 2.dp,
                            color = Color(0xFF5EEAD4),
                        )
                        Spacer(Modifier.size(8.dp))
                        Text("识别中…", fontSize = 13.sp)
                    } else {
                        Icon(
                            Icons.Filled.QrCodeScanner,
                            contentDescription = null,
                            modifier = Modifier.size(18.dp),
                        )
                        Spacer(Modifier.size(8.dp))
                        Text("从相册选择", fontSize = 13.sp)
                    }
                }
                if (target == null && !granted) {
                    Button(
                        onClick = { permission.launch(Manifest.permission.CAMERA) },
                        modifier = Modifier.weight(1f).height(46.dp),
                        shape = RoundedCornerShape(50),
                    ) {
                        Text("允许相机", fontSize = 13.sp)
                    }
                }
            }
            Spacer(Modifier.height(4.dp))
            Text(
                "二维码里只有地址和设备 ID，验证码仍需在主机的「验证码」栏读取。",
                fontSize = 11.sp,
                color = Color(0xFFA8B5C7).copy(alpha = 0.75f),
                textAlign = TextAlign.Center,
                modifier = Modifier.fillMaxWidth(),
            )
        }
    }
}

@Composable
private fun ResultCard(target: ScanTarget, onRetry: () -> Unit, onConnect: () -> Unit) {
    val address = target.address()
    val id = target.id?.let { DeviceId.display(it) }
    Surface(
        color = Color(0xFF1E2938),
        shape = RoundedCornerShape(16.dp),
        modifier = Modifier
            .fillMaxWidth()
            .border(1.dp, Color(0xFF3A4C62), RoundedCornerShape(16.dp)),
    ) {
        Column(Modifier.padding(18.dp), verticalArrangement = Arrangement.spacedBy(10.dp)) {
            Text("已识别到主机", fontSize = 12.sp, color = Color(0xFFA8B5C7))
            Text(
                target.label(),
                fontSize = 20.sp,
                fontWeight = FontWeight.SemiBold,
                color = Color(0xFFEEF3FA),
            )
            if (id != null) Field("设备 ID", id)
            target.lanEndpoint()?.let { Field("局域网地址", it) }
            Field(
                "连接地址",
                address ?: "—",
                hint = if (address != null && id != null && address == id) {
                    "通过设备 ID 服务器解析主机地址"
                } else {
                    "同一网络内直连，不经过设备 ID 服务器"
                },
            )
            Spacer(Modifier.height(2.dp))
            Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                Button(
                    onClick = onConnect,
                    enabled = address != null,
                    modifier = Modifier.weight(1f).height(46.dp),
                    shape = RoundedCornerShape(50),
                ) {
                    Text("连接", fontSize = 14.sp)
                }
                OutlinedButton(
                    onClick = onRetry,
                    modifier = Modifier.height(46.dp),
                    shape = RoundedCornerShape(50),
                ) {
                    Text("重新扫描", fontSize = 13.sp)
                }
            }
        }
    }
}

@Composable
private fun Field(label: String, value: String, hint: String? = null) {
    Column {
        Text(label, fontSize = 11.sp, color = Color(0xFFA8B5C7).copy(alpha = 0.8f))
        Text(value, fontSize = 14.sp, color = Color(0xFFEEF3FA))
        if (hint != null) {
            Text(hint, fontSize = 11.sp, color = Color(0xFFA8B5C7).copy(alpha = 0.65f))
        }
    }
}

@Composable
private fun PermissionCard(onRequest: () -> Unit, onPick: () -> Unit) {
    Surface(
        color = Color(0xFF1E2938),
        shape = RoundedCornerShape(16.dp),
        modifier = Modifier
            .fillMaxWidth()
            .border(1.dp, Color(0xFF3A4C62), RoundedCornerShape(16.dp)),
    ) {
        Column(Modifier.padding(18.dp), verticalArrangement = Arrangement.spacedBy(10.dp)) {
            Text("需要相机权限才能扫码", fontSize = 16.sp, color = Color(0xFFEEF3FA))
            Text(
                "开着相机对准电脑屏幕上的二维码即可。不想开相机时，也可以选一张二维码截图。",
                fontSize = 12.sp,
                color = Color(0xFFA8B5C7),
            )
            Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                Button(onClick = onRequest, shape = RoundedCornerShape(50)) {
                    Text("允许相机", fontSize = 13.sp)
                }
                TextButton(onClick = onPick) { Text("从相册选择", fontSize = 13.sp) }
            }
        }
    }
}

/// Camera preview plus the frame guide. The decode runs off the UI thread on a
/// single-threaded executor: ZXing's reader is not re-entrant, and one decode
/// in flight is plenty for a code that sits still in the frame.
@Composable
private fun CameraPane(onDecoded: (String) -> Unit, onUnavailable: (String) -> Unit) {
    val context = LocalContext.current
    val lifecycleOwner = LocalLifecycleOwner.current
    val previewView = remember {
        PreviewView(context).apply {
            scaleType = PreviewView.ScaleType.FILL_CENTER
            implementationMode = PreviewView.ImplementationMode.COMPATIBLE
        }
    }
    val reader = remember { newReader() }
    val executor = remember { Executors.newSingleThreadExecutor() }
    val lastTry = remember { AtomicLong(0L) }
    val done = remember { AtomicBoolean(false) }
    val main = remember { Handler(Looper.getMainLooper()) }

    DisposableEffect(Unit) {
        val future = ProcessCameraProvider.getInstance(context)
        var provider: ProcessCameraProvider? = null
        future.addListener({
            try {
                val camera = future.get()
                provider = camera
                val preview = Preview.Builder().build().also {
                    it.setSurfaceProvider(previewView.surfaceProvider)
                }
                val analysis = ImageAnalysis.Builder()
                    .setBackpressureStrategy(ImageAnalysis.STRATEGY_KEEP_ONLY_LATEST)
                    .setOutputImageFormat(ImageAnalysis.OUTPUT_IMAGE_FORMAT_RGBA_8888)
                    .build()
                analysis.setAnalyzer(executor) { proxy ->
                    try {
                        // Four looks a second is enough; a decode of a full frame
                        // costs tens of milliseconds and the code does not move.
                        val now = SystemClock.elapsedRealtime()
                        if (!done.get() && now - lastTry.get() >= 250) {
                            lastTry.set(now)
                            val text = decodeFrame(proxy, reader)
                            if (text != null && done.compareAndSet(false, true)) {
                                main.post { onDecoded(text) }
                            }
                        }
                    } catch (_: Throwable) {
                        // A frame that fails to decode is the normal case.
                    } finally {
                        proxy.close()
                    }
                }
                camera.unbindAll()
                camera.bindToLifecycle(
                    lifecycleOwner,
                    CameraSelector.DEFAULT_BACK_CAMERA,
                    preview,
                    analysis,
                )
            } catch (error: Throwable) {
                onUnavailable(error.message ?: error.javaClass.simpleName)
            }
        }, ContextCompat.getMainExecutor(context))

        onDispose {
            runCatching { provider?.unbindAll() }
            runCatching { executor.shutdownNow() }
        }
    }

    Box(
        modifier = Modifier
            .fillMaxSize()
            .background(Color.Black, RoundedCornerShape(18.dp))
            .border(1.dp, Color(0xFF3A4C62), RoundedCornerShape(18.dp)),
        contentAlignment = Alignment.Center,
    ) {
        AndroidView(factory = { previewView }, modifier = Modifier.fillMaxSize())
        FrameGuide(Modifier.size(230.dp))
        Text(
            "把电脑屏幕上的二维码放进框内",
            fontSize = 12.sp,
            color = Color(0xFFEEF3FA),
            modifier = Modifier
                .align(Alignment.BottomCenter)
                .padding(bottom = 18.dp)
                .background(Color(0xCC151D2B), RoundedCornerShape(50))
                .padding(horizontal = 12.dp, vertical = 6.dp),
        )
    }
}

/// Four corner brackets in the accent colour: enough to aim with, and it leaves
/// the middle of the picture uncovered.
@Composable
private fun FrameGuide(modifier: Modifier = Modifier) {
    Canvas(modifier = modifier) {
        val length = size.minDimension * 0.16f
        val stroke = 3.dp.toPx()
        val color = Color(0xFF5EEAD4)
        val corners = listOf(
            Offset(0f, 0f) to listOf(Offset(length, 0f), Offset(0f, length)),
            Offset(size.width, 0f) to listOf(Offset(size.width - length, 0f), Offset(size.width, length)),
            Offset(0f, size.height) to listOf(Offset(length, size.height), Offset(0f, size.height - length)),
            Offset(size.width, size.height) to listOf(
                Offset(size.width - length, size.height),
                Offset(size.width, size.height - length),
            ),
        )
        corners.forEach { (corner, ends) ->
            ends.forEach { end -> drawLine(color, corner, end, strokeWidth = stroke, cap = StrokeCap.Round) }
        }
    }
}

private fun hasCamera(context: Context): Boolean =
    ContextCompat.checkSelfPermission(context, Manifest.permission.CAMERA) ==
        PackageManager.PERMISSION_GRANTED

private fun newReader(): MultiFormatReader = MultiFormatReader().apply {
    setHints(
        mapOf(
            DecodeHintType.POSSIBLE_FORMATS to listOf(com.google.zxing.BarcodeFormat.QR_CODE),
            DecodeHintType.TRY_HARDER to true,
        ),
    )
}

/// CameraX hands back RGBA rows with padding (rowStride); this squashes them
/// into the ARGB int array ZXing's RGBLuminanceSource wants.
private fun decodeFrame(proxy: ImageProxy, reader: MultiFormatReader): String? {
    if (proxy.format != ImageAnalysis.OUTPUT_IMAGE_FORMAT_RGBA_8888) return null
    val width = proxy.width
    val height = proxy.height
    if (width <= 0 || height <= 0) return null
    val plane = proxy.planes.firstOrNull() ?: return null
    val bytes = ByteArray(plane.buffer.remaining())
    plane.buffer.get(bytes)
    val rowStride = plane.rowStride
    val pixelStride = plane.pixelStride
    if (pixelStride < 3 || rowStride <= 0) return null
    val pixels = IntArray(width * height)
    var index = 0
    for (y in 0 until height) {
        var offset = y * rowStride
        for (x in 0 until width) {
            if (offset + 2 >= bytes.size) break
            val r = bytes[offset].toInt() and 0xFF
            val g = bytes[offset + 1].toInt() and 0xFF
            val b = bytes[offset + 2].toInt() and 0xFF
            pixels[index++] = (0xFF shl 24) or (r shl 16) or (g shl 8) or b
            offset += pixelStride
        }
        if (index >= pixels.size) break
    }
    return decodePixels(pixels, width, height, reader)
}

/// Decode a picked image. The picker hands back content URIs, which are read
/// twice (bounds first) so a 4000 px screenshot is sampled down before the
/// pixel array is built.
private fun decodeImage(context: Context, uri: Uri, reader: MultiFormatReader): String? {
    val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
    context.contentResolver.openInputStream(uri)?.use { BitmapFactory.decodeStream(it, null, bounds) }
    if (bounds.outWidth <= 0 || bounds.outHeight <= 0) return null
    val options = BitmapFactory.Options().apply {
        inSampleSize = sampleSize(bounds.outWidth, bounds.outHeight)
        inPreferredConfig = Bitmap.Config.ARGB_8888
    }
    val bitmap = context.contentResolver.openInputStream(uri)?.use {
        BitmapFactory.decodeStream(it, null, options)
    } ?: return null
    val width = bitmap.width
    val height = bitmap.height
    if (width <= 0 || height <= 0) {
        bitmap.recycle()
        return null
    }
    val pixels = IntArray(width * height)
    bitmap.getPixels(pixels, 0, width, 0, 0, width, height)
    bitmap.recycle()
    decodePixels(pixels, width, height, reader)?.let { return it }
    // A screenshot of a dark-themed page can carry an inverted code; one more
    // pass on the negative costs a millisecond and saves the user the trip.
    val inverted = IntArray(pixels.size) { pixels[it] xor 0x00FFFFFF }
    return decodePixels(inverted, width, height, reader)
}

private fun sampleSize(width: Int, height: Int): Int {
    var size = 1
    while (width / size > 2048 || height / size > 2048) size *= 2
    return size
}

private fun decodePixels(pixels: IntArray, width: Int, height: Int, reader: MultiFormatReader): String? {
    return try {
        val source = RGBLuminanceSource(width, height, pixels)
        reader.decodeWithState(BinaryBitmap(HybridBinarizer(source))).text
    } catch (_: NotFoundException) {
        null
    } catch (_: Throwable) {
        null
    } finally {
        reader.reset()
    }
}
