package com.proyectoiot.app

import android.content.Context
import android.graphics.Bitmap
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import org.json.JSONObject
import java.io.File
import java.io.FileOutputStream
import java.net.HttpURLConnection
import java.net.URL

object LocalSmolVlm {
    private const val MODEL_NAME = "SmolVLM2-500M-Video-Instruct-Q8_0.gguf"
    private const val MMPROJ_NAME = "mmproj-SmolVLM2-500M-Video-Instruct-Q8_0.gguf"

    private const val MODEL_URL =
        "https://huggingface.co/ggml-org/SmolVLM2-500M-Video-Instruct-GGUF/resolve/main/$MODEL_NAME"
    private const val MMPROJ_URL =
        "https://huggingface.co/ggml-org/SmolVLM2-500M-Video-Instruct-GGUF/resolve/main/$MMPROJ_NAME"

    fun areModelsReady(context: Context): Boolean {
        val dir = File(context.filesDir, "models")
        val m = File(dir, MODEL_NAME)
        val p = File(dir, MMPROJ_NAME)
        return m.exists() && m.length() > 100_000_000L && p.exists() && p.length() > 20_000_000L
    }

    suspend fun ensureModelsDownloaded(
        context: Context,
        onProgress: (label: String, progress: Float) -> Unit
    ) = withContext(Dispatchers.IO) {
        val dir = File(context.filesDir, "models").apply { mkdirs() }
        val modelFile = File(dir, MODEL_NAME)
        val mmprojFile = File(dir, MMPROJ_NAME)

        if (!mmprojFile.exists() || mmprojFile.length() < 20_000_000L) {
            downloadFile(MMPROJ_URL, mmprojFile) { pct ->
                onProgress("Descargando proyector visual (~109 MB)...", pct)
            }
        }
        if (!modelFile.exists() || modelFile.length() < 100_000_000L) {
            downloadFile(MODEL_URL, modelFile) { pct ->
                onProgress("Descargando SmolVLM2-500M (~437 MB)...", pct)
            }
        }
    }

    private fun downloadFile(urlStr: String, dest: File, onPct: (Float) -> Unit) {
        val tmp = File(dest.parentFile, "${dest.name}.part")
        var currentUrl = urlStr
        var conn: HttpURLConnection
        var redirects = 0
        while (true) {
            conn = (URL(currentUrl).openConnection() as HttpURLConnection).apply {
                instanceFollowRedirects = false
                connectTimeout = 20_000
                readTimeout = 60_000
            }
            val code = conn.responseCode
            if (code in 301..308 && redirects < 5) {
                currentUrl = conn.getHeaderField("Location")
                conn.disconnect()
                redirects++
            } else {
                break
            }
        }
        if (conn.responseCode !in 200..299) {
            throw RuntimeException("Error descargando modelo (HTTP ${conn.responseCode})")
        }
        val total = conn.contentLengthLong.coerceAtLeast(1L)
        conn.inputStream.use { input ->
            FileOutputStream(tmp).use { output ->
                val buf = ByteArray(64 * 1024)
                var downloaded = 0L
                while (true) {
                    val n = input.read(buf)
                    if (n <= 0) break
                    output.write(buf, 0, n)
                    downloaded += n
                    onPct((downloaded.toFloat() / total).coerceIn(0f, 1f))
                }
            }
        }
        conn.disconnect()
        if (dest.exists()) dest.delete()
        if (!tmp.renameTo(dest)) {
            throw RuntimeException("No se pudo guardar ${dest.name}")
        }
    }

    suspend fun analyzeProduct(context: Context, bitmap: Bitmap): AiAnalysisResult =
        withContext(Dispatchers.IO) {
            val t0 = System.currentTimeMillis()
            val bin = File(context.applicationInfo.nativeLibraryDir, "libllama_mtmd.so")
            if (!bin.exists()) {
                throw RuntimeException("Binario local libllama_mtmd.so no encontrado en ${bin.absolutePath}")
            }

            val dir = File(context.filesDir, "models")
            val modelFile = File(dir, MODEL_NAME)
            val mmprojFile = File(dir, MMPROJ_NAME)
            if (!modelFile.exists() || !mmprojFile.exists()) {
                throw RuntimeException("Modelos SmolVLM2-500M no descargados aún")
            }

            // Redimensionar a max 512px para inferencia rápida en móvil
            val maxSide = 512
            val scaled = if (bitmap.width > maxSide || bitmap.height > maxSide) {
                val ratio = maxSide.toFloat() / maxOf(bitmap.width, bitmap.height)
                Bitmap.createScaledBitmap(
                    bitmap,
                    (bitmap.width * ratio).toInt().coerceAtLeast(1),
                    (bitmap.height * ratio).toInt().coerceAtLeast(1),
                    true
                )
            } else {
                bitmap
            }

            val imgFile = File(context.cacheDir, "smolvlm_input.jpg")
            FileOutputStream(imgFile).use { scaled.compress(Bitmap.CompressFormat.JPEG, 85, it) }

            val prompt =
                "Identify the main object/product in this image and classify its storage category " +
                "as one of: cold_drink, fresh_produce, dairy_meat, cooked_food, dry_food, non_food. " +
                "Return ONLY a JSON object with keys: product (short name in Spanish), category, " +
                "target_temp (optimal storage Celsius), target_hum (optimal storage humidity percent). " +
                "No markdown, no extra text."

            val threads = Runtime.getRuntime().availableProcessors().coerceIn(2, 4)
            val pb = ProcessBuilder(
                bin.absolutePath,
                "-m", modelFile.absolutePath,
                "--mmproj", mmprojFile.absolutePath,
                "--image", imgFile.absolutePath,
                "-p", prompt,
                "-n", "96",
                "--temp", "0.3",
                "-t", threads.toString()
            )
            pb.redirectErrorStream(false)
            val proc = pb.start()
            val stdout = proc.inputStream.bufferedReader().readText()
            val stderr = proc.errorStream.bufferedReader().readText()
            val exitCode = proc.waitFor()

            val elapsedSec = ((System.currentTimeMillis() - t0) / 1000.0)
            val roundedElapsed = kotlin.math.round(elapsedSec * 100.0) / 100.0

            val match = Regex("\\{[\\s\\S]*?\\}").findAll(stdout).lastOrNull()
                ?: throw RuntimeException(
                    "SmolVLM2 (exit $exitCode) no devolvió JSON: ${stdout.take(160)} ${stderr.takeLast(120)}"
                )

            val json = JSONObject(match.value)
            val product = json.optString("product", "Producto").trim()
            val category = json.optString("category", "").lowercase().trim()
            val rawTemp = json.optDouble("target_temp", Double.NaN)
            val rawHum = json.optDouble("target_hum", Double.NaN)

            val (fallbackTemp, fallbackHum) = recommendByCategoryAndName(category, product)
            val useFallback = rawTemp.isNaN() || rawHum.isNaN() ||
                rawTemp == rawHum || rawHum < 25.0 || rawHum > 98.0 || rawTemp < -10.0 || rawTemp > 65.0

            AiAnalysisResult(
                product = product,
                targetTemp = if (useFallback) fallbackTemp else rawTemp,
                targetHum = if (useFallback) fallbackHum else rawHum,
                applied = false,
                elapsedSec = roundedElapsed
            )
        }

    private fun recommendByCategoryAndName(category: String, product: String): Pair<Double, Double> {
        val p = product.lowercase()
        return when {
            category == "cold_drink" || listOf("coca", "cola", "soda", "gaseosa", "bebida", "jugo", "agua", "cerveza", "drink", "bottle").any { it in p } ->
                4.0 to 50.0
            category == "fresh_produce" || listOf("fruta", "verdura", "manzana", "tomate", "lechuga", "banano", "fresa", "fruit", "vegetable").any { it in p } ->
                8.0 to 85.0
            category == "dairy_meat" || listOf("leche", "queso", "yogur", "carne", "pollo", "pescado", "milk", "cheese", "meat").any { it in p } ->
                3.0 to 75.0
            category == "cooked_food" || listOf("taco", "pizza", "arroz", "comida", "sopa", "empanada", "hamburguesa", "food").any { it in p } ->
                5.0 to 70.0
            category == "dry_food" || listOf("pan", "galleta", "cereal", "café", "cafe", "harina", "bread", "snack", "chocolate").any { it in p } ->
                19.0 to 45.0
            category == "non_food" || listOf("llave", "key", "metal", "celular", "libro", "caja", "herramienta").any { it in p } ->
                22.0 to 40.0
            else -> 16.0 to 55.0
        }
    }
}

