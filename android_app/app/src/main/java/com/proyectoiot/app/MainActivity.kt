package com.proyectoiot.app

import android.Manifest
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.net.Uri
import android.os.Bundle
import android.util.Base64
import androidx.activity.ComponentActivity
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.json.JSONObject
import java.io.ByteArrayOutputStream
import java.net.HttpURLConnection
import java.net.URL

private const val BASE_URL = "https://mqtt.aprendizaje-guiado.com"
private const val DEFAULT_ESTIMATED_AI_SECONDS = 40
private const val MAX_HISTORY_SAMPLES = 5

data class TelemetryState(
    val connected: Boolean = false,
    val tAmb: Double? = null,
    val hAmb: Double? = null,
    val tDis: Double? = null,
    val tProd: Double? = null,
    val targetTemp: Double? = null,
    val tempCtrl: Boolean = false,
    val targetHum: Double? = null,
    val humCtrl: Boolean = false,
    val relays: Map<String, Boolean> = emptyMap(),
    val overheat: Boolean = false
)

data class AiAnalysisResult(
    val product: String,
    val targetTemp: Double,
    val targetHum: Double,
    val applied: Boolean,
    val elapsedSec: Double
)

class MainActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContent {
            MaterialTheme(colorScheme = darkColorScheme()) {
                IoTDashboardScreen()
            }
        }
    }
}

@Composable
fun IoTDashboardScreen() {
    val scope = rememberCoroutineScope()
    val context = LocalContext.current
    var telemetry by remember { mutableStateOf(TelemetryState()) }
    var inTemp by remember { mutableStateOf("") }
    var inHum by remember { mutableStateOf("") }
    var statusMsg by remember { mutableStateOf("") }

    // Estado del procesamiento IA (Qwen2.5-VL 7B) con promedio adaptativo persistente
    val prefs = remember { context.getSharedPreferences("iot_ai_prefs", android.content.Context.MODE_PRIVATE) }
    var durationHistory by remember {
        mutableStateOf<List<Double>>(
            prefs.getString("ai_durations", "")
                ?.split(",")
                ?.filter { it.isNotBlank() }
                ?.mapNotNull { it.toDoubleOrNull() }
                ?: emptyList()
        )
    }
    val estimatedAiSeconds = remember(durationHistory) {
        if (durationHistory.isEmpty()) DEFAULT_ESTIMATED_AI_SECONDS
        else durationHistory.average().toInt().coerceAtLeast(3)
    }
    var isAnalyzing by remember { mutableStateOf(false) }
    var isDownloadingModel by remember { mutableStateOf(false) }
    var downloadLabel by remember { mutableStateOf("") }
    var downloadProgress by remember { mutableFloatStateOf(0f) }
    var remainingSec by remember { mutableIntStateOf(estimatedAiSeconds) }
    var aiProgress by remember { mutableFloatStateOf(0f) }
    var aiResult by remember { mutableStateOf<AiAnalysisResult?>(null) }
    var aiError by remember { mutableStateOf<String?>(null) }
    var selectedBitmap by remember { mutableStateOf<Bitmap?>(null) }

    // Polling de telemetría cada 2 segundos
    LaunchedEffect(Unit) {
        while (true) {
            telemetry = fetchTelemetry()
            delay(2000)
        }
    }

    // Barra de progreso y cuenta regresiva basada en el promedio de las últimas ejecuciones
    LaunchedEffect(isAnalyzing) {
        if (isAnalyzing) {
            val est = estimatedAiSeconds
            remainingSec = est
            aiProgress = 0f
            val totalSteps = est * 10
            for (step in 1..totalSteps) {
                if (!isAnalyzing) break
                delay(100)
                aiProgress = (step.toFloat() / totalSteps).coerceAtMost(0.95f)
                remainingSec = ((totalSteps - step) / 10).coerceAtLeast(1)
            }
        } else {
            aiProgress = 1f
        }
    }

    val runAiOnBitmap: (Bitmap) -> Unit = { bitmap ->
        selectedBitmap = bitmap
        scope.launch {
            aiError = null
            aiResult = null
            try {
                if (!LocalSmolVlm.areModelsReady(context)) {
                    isDownloadingModel = true
                    LocalSmolVlm.ensureModelsDownloaded(context) { label, pct ->
                        downloadLabel = label
                        downloadProgress = pct
                    }
                    isDownloadingModel = false
                }
                isAnalyzing = true
                val res = LocalSmolVlm.analyzeProduct(context, bitmap)
                aiResult = res
                if (res.elapsedSec > 0.5) {
                    val updated = (durationHistory + res.elapsedSec).takeLast(MAX_HISTORY_SAMPLES)
                    durationHistory = updated
                    prefs.edit().putString("ai_durations", updated.joinToString(",")).apply()
                }
                statusMsg = "SmolVLM2 local listo (${res.elapsedSec}s). Pulsa Aceptar y Aplicar."
            } catch (e: Exception) {
                aiError = e.message ?: "Error al analizar imagen"
            } finally {
                isDownloadingModel = false
                isAnalyzing = false
            }
        }
    }

    val cameraLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.TakePicturePreview()
    ) { bitmap: Bitmap? ->
        if (bitmap != null) runAiOnBitmap(bitmap)
    }

    val galleryLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.GetContent()
    ) { uri: Uri? ->
        if (uri != null) {
            try {
                val bmp = context.contentResolver.openInputStream(uri)?.use {
                    BitmapFactory.decodeStream(it)
                }
                if (bmp != null) runAiOnBitmap(bmp)
                else aiError = "No se pudo leer la imagen seleccionada"
            } catch (e: Exception) {
                aiError = "Error abriendo imagen: ${e.message}"
            }
        }
    }

    val permissionLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.RequestPermission()
    ) { granted ->
        if (granted) cameraLauncher.launch(null)
        else aiError = "Permiso de cámara denegado"
    }

    Column(
        modifier = Modifier
            .fillMaxSize()
            .background(Color(0xFF0F172A))
            .statusBarsPadding()
            .navigationBarsPadding()
            .verticalScroll(rememberScrollState())
            .padding(horizontal = 12.dp, vertical = 8.dp),
        verticalArrangement = Arrangement.spacedBy(8.dp)
    ) {
        // Encabezado
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically
        ) {
            Text(
                "Control Ambiental IoT",
                fontSize = 18.sp,
                fontWeight = FontWeight.Bold,
                color = Color(0xFFF8FAFC)
            )
            Surface(
                color = if (telemetry.connected) Color(0x3322C55E) else Color(0x33EF4444),
                shape = RoundedCornerShape(50)
            ) {
                Text(
                    text = if (telemetry.connected) "MQTTS Conectado" else "Desconectado",
                    color = if (telemetry.connected) Color(0xFF22C55E) else Color(0xFFEF4444),
                    fontWeight = FontWeight.SemiBold,
                    fontSize = 11.sp,
                    modifier = Modifier.padding(horizontal = 8.dp, vertical = 3.dp)
                )
            }
        }

        // Tarjetas de sensores (compactas)
        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            SensorCard("Temp. Ambiente", telemetry.tAmb?.let { "%.1f °C".format(it) } ?: "-- °C", Modifier.weight(1f))
            SensorCard("Humedad Amb.", telemetry.hAmb?.let { "%.1f %%".format(it) } ?: "-- %", Modifier.weight(1f))
        }
        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            SensorCard("Temp. Disipador", telemetry.tDis?.let { "%.1f °C".format(it) } ?: "-- °C", Modifier.weight(1f))
            SensorCard("Temp. Producto", telemetry.tProd?.let { "%.1f °C".format(it) } ?: "-- °C", Modifier.weight(1f))
        }

        // Sección IA: Foto de producto (Qwen2.5-VL 7B)
        Card(
            colors = CardDefaults.cardColors(containerColor = Color(0xFF1E293B)),
            shape = RoundedCornerShape(10.dp),
            modifier = Modifier.fillMaxWidth()
        ) {
            Column(Modifier.padding(10.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Text("Detección Local con IA (SmolVLM2-500M)", color = Color(0xFF94A3B8), fontSize = 12.sp)
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp)
                ) {
                    Button(
                        onClick = { permissionLauncher.launch(Manifest.permission.CAMERA) },
                        enabled = !isAnalyzing && !isDownloadingModel,
                        colors = ButtonDefaults.buttonColors(containerColor = Color(0xFF38BDF8)),
                        contentPadding = PaddingValues(vertical = 6.dp),
                        modifier = Modifier.weight(1f).height(38.dp)
                    ) {
                        Text(
                            if (isAnalyzing) "Analizando..." else "Tomar Foto",
                            color = Color(0xFF082F49),
                            fontWeight = FontWeight.Bold,
                            fontSize = 13.sp
                        )
                    }
                    Button(
                        onClick = { galleryLauncher.launch("image/*") },
                        enabled = !isAnalyzing && !isDownloadingModel,
                        colors = ButtonDefaults.buttonColors(containerColor = Color(0xFF818CF8)),
                        contentPadding = PaddingValues(vertical = 6.dp),
                        modifier = Modifier.weight(1f).height(38.dp)
                    ) {
                        Text(
                            "Subir Imagen",
                            color = Color.White,
                            fontWeight = FontWeight.Bold,
                            fontSize = 13.sp
                        )
                    }
                }

                if (isDownloadingModel) {
                    LinearProgressIndicator(
                        progress = { downloadProgress },
                        modifier = Modifier.fillMaxWidth().height(6.dp),
                        color = Color(0xFF818CF8),
                        trackColor = Color(0xFF334155)
                    )
                    Text(
                        "$downloadLabel ${(downloadProgress * 100).toInt()}%",
                        color = Color(0xFF818CF8),
                        fontSize = 12.sp
                    )
                }

                if (isAnalyzing) {
                    LinearProgressIndicator(
                        progress = { aiProgress },
                        modifier = Modifier.fillMaxWidth().height(6.dp),
                        color = Color(0xFF38BDF8),
                        trackColor = Color(0xFF334155)
                    )
                    Text(
                        "Procesando imagen... Tiempo restante estimado: ~${remainingSec}s",
                        color = Color(0xFF38BDF8),
                        fontSize = 12.sp
                    )
                }

                aiResult?.let { r ->
                    Surface(
                        color = Color(0xFF0F172A),
                        shape = RoundedCornerShape(8.dp),
                        modifier = Modifier.fillMaxWidth()
                    ) {
                        Column(Modifier.padding(10.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                            Text(
                                "Producto: ${r.product} (${r.elapsedSec}s)",
                                color = Color(0xFFF8FAFC),
                                fontWeight = FontWeight.Bold,
                                fontSize = 13.sp
                            )
                            Text(
                                "Sugerencia → Temp: ${r.targetTemp} °C  |  Hum: ${r.targetHum} %",
                                color = Color(0xFF38BDF8),
                                fontSize = 12.sp
                            )
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                horizontalArrangement = Arrangement.spacedBy(8.dp)
                            ) {
                                Button(
                                    onClick = {
                                        scope.launch {
                                            val cmd = "T:%.1f, H:%.1f".format(r.targetTemp, r.targetHum)
                                            statusMsg = sendCmd(cmd)
                                            aiResult = r.copy(applied = true)
                                        }
                                    },
                                    enabled = !r.applied,
                                    colors = ButtonDefaults.buttonColors(containerColor = Color(0xFF22C55E)),
                                    contentPadding = PaddingValues(vertical = 4.dp),
                                    modifier = Modifier.weight(1f).height(34.dp)
                                ) {
                                    Text(
                                        if (r.applied) "Aplicado ✓" else "Aceptar y Aplicar",
                                        color = Color(0xFF052E16),
                                        fontWeight = FontWeight.Bold,
                                        fontSize = 12.sp
                                    )
                                }
                                OutlinedButton(
                                    onClick = { aiResult = null },
                                    contentPadding = PaddingValues(vertical = 4.dp),
                                    modifier = Modifier.height(34.dp)
                                ) {
                                    Text("Descartar", fontSize = 12.sp, color = Color(0xFF94A3B8))
                                }
                            }
                        }
                    }
                }

                aiError?.let { err ->
                    Text("Error IA: $err", color = Color(0xFFEF4444), fontSize = 12.sp)
                }
            }
        }

        // Consignas y Relés (los 5 relés visibles en una sola fila)
        Card(
            colors = CardDefaults.cardColors(containerColor = Color(0xFF1E293B)),
            shape = RoundedCornerShape(10.dp),
            modifier = Modifier.fillMaxWidth()
        ) {
            Column(Modifier.padding(10.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Text(
                    "Objetivo: ${telemetry.targetTemp ?: "--"}°C (${if (telemetry.tempCtrl) "ON" else "OFF"}) | " +
                        "Hum: ${telemetry.targetHum ?: "--"}% (${if (telemetry.humCtrl) "ON" else "OFF"})",
                    color = Color(0xFFF8FAFC),
                    fontSize = 12.sp
                )
                val labels = listOf(
                    "dis" to "DIS", "pel" to "PEL", "rad" to "CAL",
                    "v_des" to "DESH", "hum" to "HUM"
                )
                Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                    labels.forEach { (k, label) ->
                        val isOn = telemetry.relays[k] == true
                        Surface(
                            color = if (isOn) Color(0xFF22C55E) else Color(0xFF475569),
                            shape = RoundedCornerShape(6.dp),
                            modifier = Modifier.weight(1f)
                        ) {
                            Box(
                                contentAlignment = Alignment.Center,
                                modifier = Modifier.padding(vertical = 4.dp)
                            ) {
                                Text(
                                    "$label:${if (isOn) "ON" else "OFF"}",
                                    color = if (isOn) Color(0xFF052E16) else Color.White,
                                    fontSize = 10.sp,
                                    fontWeight = FontWeight.Bold
                                )
                            }
                        }
                    }
                }
            }
        }

        // Control manual compacto
        Card(
            colors = CardDefaults.cardColors(containerColor = Color(0xFF1E293B)),
            shape = RoundedCornerShape(10.dp),
            modifier = Modifier.fillMaxWidth()
        ) {
            Column(Modifier.padding(10.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Row(horizontalArrangement = Arrangement.spacedBy(6.dp), verticalAlignment = Alignment.CenterVertically) {
                    OutlinedTextField(
                        value = inTemp,
                        onValueChange = { inTemp = it },
                        placeholder = { Text("T °C", fontSize = 12.sp) },
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Decimal),
                        modifier = Modifier.weight(1f).height(48.dp),
                        singleLine = true
                    )
                    Button(
                        onClick = { if (inTemp.isNotBlank()) scope.launch { statusMsg = sendCmd("T:$inTemp") } },
                        contentPadding = PaddingValues(horizontal = 10.dp),
                        modifier = Modifier.height(40.dp)
                    ) { Text("T", fontSize = 12.sp) }

                    OutlinedTextField(
                        value = inHum,
                        onValueChange = { inHum = it },
                        placeholder = { Text("H %", fontSize = 12.sp) },
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Decimal),
                        modifier = Modifier.weight(1f).height(48.dp),
                        singleLine = true
                    )
                    Button(
                        onClick = { if (inHum.isNotBlank()) scope.launch { statusMsg = sendCmd("H:$inHum") } },
                        contentPadding = PaddingValues(horizontal = 10.dp),
                        modifier = Modifier.height(40.dp)
                    ) { Text("H", fontSize = 12.sp) }

                    Button(
                        onClick = { scope.launch { statusMsg = sendCmd("STOP") } },
                        colors = ButtonDefaults.buttonColors(containerColor = Color(0xFFEF4444)),
                        contentPadding = PaddingValues(horizontal = 10.dp),
                        modifier = Modifier.height(40.dp)
                    ) { Text("STOP", color = Color.White, fontWeight = FontWeight.Bold, fontSize = 12.sp) }
                }

                if (statusMsg.isNotBlank()) {
                    Text(statusMsg, color = Color(0xFF94A3B8), fontSize = 11.sp)
                }
            }
        }

        // Vista previa de la foto del producto en la parte inferior (acotada al diseño)
        selectedBitmap?.let { bmp ->
            Card(
                colors = CardDefaults.cardColors(containerColor = Color(0xFF1E293B)),
                shape = RoundedCornerShape(10.dp),
                modifier = Modifier.fillMaxWidth()
            ) {
                Column(Modifier.padding(8.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    Text("Imagen del producto", color = Color(0xFF94A3B8), fontSize = 11.sp)
                    Image(
                        bitmap = bmp.asImageBitmap(),
                        contentDescription = "Foto del producto",
                        contentScale = ContentScale.Crop,
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(120.dp)
                            .clip(RoundedCornerShape(8.dp))
                    )
                }
            }
        }
    }
}

@Composable
fun SensorCard(title: String, value: String, modifier: Modifier = Modifier) {
    Card(
        colors = CardDefaults.cardColors(containerColor = Color(0xFF1E293B)),
        shape = RoundedCornerShape(10.dp),
        modifier = modifier
    ) {
        Column(Modifier.padding(horizontal = 12.dp, vertical = 8.dp)) {
            Text(title, color = Color(0xFF94A3B8), fontSize = 11.sp)
            Text(value, color = Color(0xFF38BDF8), fontSize = 19.sp, fontWeight = FontWeight.Bold)
        }
    }
}

private fun bitmapToBase64(bitmap: Bitmap): String {
    val maxSide = 1024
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
    val out = ByteArrayOutputStream()
    scaled.compress(Bitmap.CompressFormat.JPEG, 80, out)
    return Base64.encodeToString(out.toByteArray(), Base64.NO_WRAP)
}

private suspend fun fetchTelemetry(): TelemetryState = withContext(Dispatchers.IO) {
    try {
        val conn = (URL("$BASE_URL/api/telemetry").openConnection() as HttpURLConnection).apply {
            requestMethod = "GET"
            connectTimeout = 5000
            readTimeout = 5000
        }
        val body = conn.inputStream.bufferedReader().readText()
        val root = JSONObject(body)
        val connected = root.optBoolean("connected", false)
        val d = root.optJSONObject("data")
        if (d == null || !d.has("t_amb")) {
            TelemetryState(connected = connected)
        } else {
            val rObj = d.optJSONObject("relays")
            val relays = mutableMapOf<String, Boolean>()
            if (rObj != null) {
                rObj.keys().forEach { k -> relays[k] = rObj.optBoolean(k, false) }
            }
            TelemetryState(
                connected = connected,
                tAmb = d.optDouble("t_amb"),
                hAmb = d.optDouble("h_amb"),
                tDis = d.optDouble("t_dis"),
                tProd = d.optDouble("t_prod"),
                targetTemp = d.optDouble("target_temp"),
                tempCtrl = d.optBoolean("temp_ctrl", false),
                targetHum = d.optDouble("target_hum"),
                humCtrl = d.optBoolean("hum_ctrl", false),
                relays = relays,
                overheat = d.optBoolean("overheat", false)
            )
        }
    } catch (_: Exception) {
        TelemetryState(connected = false)
    }
}

private suspend fun sendCmd(cmd: String): String = withContext(Dispatchers.IO) {
    try {
        val conn = (URL("$BASE_URL/api/cmd").openConnection() as HttpURLConnection).apply {
            requestMethod = "POST"
            doOutput = true
            setRequestProperty("Content-Type", "application/json")
            connectTimeout = 5000
            readTimeout = 5000
        }
        val payload = JSONObject().put("command", cmd).toString()
        conn.outputStream.use { it.write(payload.toByteArray()) }
        if (conn.responseCode in 200..299) "Comando enviado: $cmd"
        else "Error HTTP ${conn.responseCode}"
    } catch (e: Exception) {
        "Error de red: ${e.message}"
    }
}

private suspend fun analyzeProductWithAi(imageBase64: String): AiAnalysisResult = withContext(Dispatchers.IO) {
    val conn = (URL("$BASE_URL/api/analyze-product").openConnection() as HttpURLConnection).apply {
        requestMethod = "POST"
        doOutput = true
        setRequestProperty("Content-Type", "application/json")
        connectTimeout = 15000
        readTimeout = 120000
    }
    val payload = JSONObject()
        .put("image_base64", imageBase64)
        .put("mime_type", "image/jpeg")
        .put("auto_apply", false)
        .toString()
    conn.outputStream.use { it.write(payload.toByteArray()) }

    val stream = if (conn.responseCode in 200..299) conn.inputStream else conn.errorStream
    val body = stream.bufferedReader().readText()
    if (conn.responseCode !in 200..299) {
        throw RuntimeException("HTTP ${conn.responseCode}: $body")
    }
    val json = JSONObject(body)
    AiAnalysisResult(
        product = json.getString("product"),
        targetTemp = json.getDouble("target_temp"),
        targetHum = json.getDouble("target_hum"),
        applied = json.optBoolean("applied", false),
        elapsedSec = json.optDouble("elapsed_sec", 0.0)
    )
}

