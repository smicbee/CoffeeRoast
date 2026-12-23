package de.coffeeroast.app.web

import android.annotation.SuppressLint
import android.content.Intent
import android.graphics.Bitmap
import android.net.Uri
import android.util.Log
import android.util.Base64
import android.webkit.CookieManager
import android.webkit.WebResourceError
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import android.webkit.WebSettings
import android.webkit.ValueCallback
import android.webkit.WebChromeClient
import android.webkit.WebView
import android.webkit.WebViewClient
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.core.content.FileProvider
import de.coffeeroast.app.BuildConfig
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import okhttp3.OkHttpClient
import okhttp3.Request

private const val BUNDLED_UI_ASSET = "device-ui.html"
private const val OTA_ORIGIN = "https://coffeeroast.michaelbeetz.de"
private const val MAX_OTA_RESOURCE_BYTES = 3_500_000L
private const val OTA_LOG_TAG = "CoffeeRoastOTA"

private fun readBoundedOtaBody(response: okhttp3.Response): ByteArray? {
    val declared = response.body.contentLength()
    if (declared > MAX_OTA_RESOURCE_BYTES) return null
    val output = ByteArrayOutputStream(if (declared in 1..MAX_OTA_RESOURCE_BYTES) declared.toInt() else 16_384)
    val buffer = ByteArray(16_384)
    response.body.byteStream().use { input ->
        while (true) {
            val count = input.read(buffer)
            if (count < 0) break
            if (output.size().toLong() + count > MAX_OTA_RESOURCE_BYTES) return null
            output.write(buffer, 0, count)
        }
    }
    return output.toByteArray().takeIf { it.isNotEmpty() }
}

private fun otaResource(client: OkHttpClient, url: String): WebResourceResponse {
    val response = runCatching {
        client.newCall(Request.Builder().url(url).get().build()).execute()
    }.getOrElse {
        Log.w(OTA_LOG_TAG, "Pinned OTA request failed", it)
        return WebResourceResponse("text/plain", "utf-8", 502, "Update server unavailable", emptyMap(), ByteArrayInputStream(ByteArray(0)))
    }
    if (!response.isSuccessful) {
        Log.w(OTA_LOG_TAG, "Pinned OTA response rejected: HTTP ${response.code}")
        response.close()
        return WebResourceResponse("text/plain", "utf-8", 502, "Invalid update resource", emptyMap(), ByteArrayInputStream(ByteArray(0)))
    }
    val body = response.body
    val mediaType = body.contentType()
    val mimeType = mediaType?.let { "${it.type}/${it.subtype}" }
        ?: if (url.endsWith(".json")) "application/json" else "application/octet-stream"
    val bytes = readBoundedOtaBody(response)
    response.close()
    if (bytes == null) {
        Log.w(OTA_LOG_TAG, "Pinned OTA response exceeded the bounded size")
        return WebResourceResponse("text/plain", "utf-8", 502, "Invalid update resource", emptyMap(), ByteArrayInputStream(ByteArray(0)))
    }
    val headers = mapOf(
        "Access-Control-Allow-Origin" to "*",
        "Content-Length" to bytes.size.toString(),
        "Cache-Control" to (response.header("Cache-Control") ?: "no-store"),
        "X-Content-Type-Options" to "nosniff",
    )
    return WebResourceResponse(
        mimeType,
        mediaType?.parameter("charset") ?: if (mimeType == "application/json") "utf-8" else null,
        response.code,
        response.message.ifBlank { "OK" },
        headers,
        ByteArrayInputStream(bytes),
    )
}

private fun bundledUiWithPolicy(html: String, baseUrl: String, livePort: Int): String {
    val host = Uri.parse(baseUrl).host ?: error("CoffeeRoast base URL has no host")
    val policy = "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; " +
        "connect-src 'self' ws://$host:$livePort $OTA_ORIGIN; img-src data:; " +
        "object-src 'none'; frame-src 'none'; base-uri 'none'; form-action 'self'"
    val marker = "<head>"
    check(html.contains(marker)) { "Bundled CoffeeRoast UI has no head element" }
    return html.replace(
        marker,
        "$marker\n<meta http-equiv=\"Content-Security-Policy\" content=\"$policy\">",
        ignoreCase = false,
    )
}

@SuppressLint("SetJavaScriptEnabled")
@Composable
fun DeviceControllerView(baseUrl: String, livePort: Int, modifier: Modifier = Modifier) {
    val policy = remember(baseUrl, livePort) { DeviceWebNavigationPolicy.from(baseUrl, livePort) }
    var loading by remember(baseUrl) { mutableStateOf(true) }
    var error by remember(baseUrl) { mutableStateOf<String?>(null) }
    var pendingFileCallback by remember { mutableStateOf<ValueCallback<Array<Uri>>?>(null) }
    val otaClient = remember {
        OkHttpClient.Builder().followRedirects(false).followSslRedirects(false).build()
    }
    val filePicker = rememberLauncherForActivityResult(ActivityResultContracts.GetContent()) { uri ->
        val callback = pendingFileCallback
        pendingFileCallback = null
        callback?.onReceiveValue(uri?.let { arrayOf(it) })
    }

    Box(modifier) {
        AndroidView(
            modifier = Modifier.fillMaxSize(),
            factory = { context ->
                val bundledUi = context.assets.open(BUNDLED_UI_ASSET).bufferedReader().use { it.readText() }
                val viewportCompatibility = context.assets.open("device-viewport.html").bufferedReader().use { it.readText() }
                check(bundledUi.contains("</head>")) { "Bundled CoffeeRoast UI has no closing head element" }
                val html = bundledUiWithPolicy(
                    bundledUi.replace("</head>", viewportCompatibility + "</head>"), baseUrl, livePort,
                )
                WebView.setWebContentsDebuggingEnabled(BuildConfig.DEBUG)
                WebView(context).apply {
                    setBackgroundColor(android.graphics.Color.rgb(15, 18, 22))
                    settings.javaScriptEnabled = true
                    settings.domStorageEnabled = true
                    settings.databaseEnabled = false
                    settings.allowFileAccess = false
                    settings.allowContentAccess = false
                    settings.javaScriptCanOpenWindowsAutomatically = false
                    settings.setSupportMultipleWindows(false)
                    settings.mixedContentMode = WebSettings.MIXED_CONTENT_NEVER_ALLOW
                    settings.cacheMode = WebSettings.LOAD_DEFAULT
                    CookieManager.getInstance().setAcceptThirdPartyCookies(this, false)
                    webChromeClient = object : WebChromeClient() {
                        override fun onShowFileChooser(
                            webView: WebView,
                            filePathCallback: ValueCallback<Array<Uri>>,
                            fileChooserParams: FileChooserParams,
                        ): Boolean {
                            pendingFileCallback?.onReceiveValue(null)
                            pendingFileCallback = filePathCallback
                            filePicker.launch("*/*")
                            return true
                        }
                    }
                    setDownloadListener { url, _, _, mimeType, _ ->
                        val prefix = "data:application/vnd.coffeeroast.recipe-record;base64,"
                        if (mimeType != "application/vnd.coffeeroast.recipe-record" ||
                            !url.startsWith(prefix)
                        ) return@setDownloadListener
                        val bytes = runCatching {
                            Base64.decode(url.removePrefix(prefix), Base64.DEFAULT)
                        }.getOrNull() ?: return@setDownloadListener
                        if (bytes.isEmpty() || bytes.size > 2432) return@setDownloadListener
                        val directory = File(context.cacheDir, "shared_recipes").apply { mkdirs() }
                        val file = File(directory, "CoffeeRoast-Rezept-${System.currentTimeMillis()}.crr")
                        if (runCatching { file.writeBytes(bytes) }.isFailure) return@setDownloadListener
                        val uri = FileProvider.getUriForFile(
                            context,
                            "${context.packageName}.fileprovider",
                            file,
                        )
                        val share = Intent(Intent.ACTION_SEND).apply {
                            type = "application/vnd.coffeeroast.recipe-record"
                            putExtra(Intent.EXTRA_STREAM, uri)
                            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
                        }
                        context.startActivity(Intent.createChooser(share, "Rezept teilen"))
                    }
                    webViewClient = object : WebViewClient() {
                        private var initialBundledDocumentPending = true

                        override fun shouldOverrideUrlLoading(view: WebView, request: WebResourceRequest): Boolean =
                            !policy.allows(request.url.toString())

                        override fun shouldInterceptRequest(view: WebView, request: WebResourceRequest): WebResourceResponse? {
                            if (request.isForMainFrame && initialBundledDocumentPending &&
                                request.url.scheme == "data"
                            ) {
                                initialBundledDocumentPending = false
                                return null
                            }
                            val requestUrl = request.url.toString()
                            if (policy.allows(requestUrl)) return null
                            if (policy.allowsOtaResource(requestUrl)) return otaResource(otaClient, requestUrl)
                            return WebResourceResponse(
                                "text/plain",
                                "utf-8",
                                403,
                                "Blocked by CoffeeRoast local policy",
                                emptyMap(),
                                ByteArrayInputStream(ByteArray(0)),
                            )
                        }

                        override fun onPageStarted(view: WebView, url: String, favicon: Bitmap?) {
                            loading = true
                            error = null
                        }

                        override fun onPageFinished(view: WebView, url: String) {
                            loading = false
                        }

                        override fun onReceivedError(view: WebView, request: WebResourceRequest,
                                                     resourceError: WebResourceError) {
                            if (request.isForMainFrame) {
                                loading = false
                                error = "Geräteoberfläche konnte nicht geladen werden"
                            }
                        }
                    }
                    loadDataWithBaseURL(
                        baseUrl.trimEnd('/') + "/",
                        html,
                        "text/html",
                        "UTF-8",
                        null,
                    )
                }
            },
            update = { },
            onRelease = { view ->
                pendingFileCallback?.onReceiveValue(null)
                pendingFileCallback = null
                view.stopLoading()
                view.webChromeClient = WebChromeClient()
                view.webViewClient = WebViewClient()
                view.loadUrl("about:blank")
                view.destroy()
            },
        )
        if (loading) CircularProgressIndicator(Modifier.align(Alignment.Center))
        error?.let {
            Text(it, color = Color(0xFFFF6B6B), modifier = Modifier.align(Alignment.Center).padding(24.dp))
        }
    }
}
