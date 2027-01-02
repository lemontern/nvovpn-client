package org.amnezia.vpn

import android.annotation.SuppressLint
import android.app.ActivityManager
import android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND_SERVICE
import android.app.NotificationManager
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo.FOREGROUND_SERVICE_TYPE_MANIFEST
import android.content.pm.ServiceInfo.FOREGROUND_SERVICE_TYPE_SYSTEM_EXEMPTED
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.net.VpnService
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.Message
import android.os.Messenger
import android.os.PowerManager
import android.os.Process
import android.os.SystemClock
import androidx.annotation.MainThread
import androidx.core.app.ServiceCompat
import androidx.core.content.ContextCompat
import androidx.core.content.getSystemService
import java.net.HttpURLConnection
import java.net.URL
import java.net.UnknownHostException
import java.util.concurrent.ConcurrentHashMap
import kotlin.LazyThreadSafetyMode.NONE
import kotlin.coroutines.coroutineContext
import kotlinx.coroutines.CoroutineExceptionHandler
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.TimeoutCancellationException
import kotlinx.coroutines.cancel
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.withContext
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.drop
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout
import kotlinx.coroutines.withTimeoutOrNull
import org.amnezia.vpn.protocol.BadConfigException
import org.amnezia.vpn.protocol.ProtocolState.CONNECTED
import org.amnezia.vpn.protocol.ProtocolState.CONNECTING
import org.amnezia.vpn.protocol.ProtocolState.DISCONNECTED
import org.amnezia.vpn.protocol.ProtocolState.DISCONNECTING
import org.amnezia.vpn.protocol.ProtocolState.RECONNECTING
import org.amnezia.vpn.protocol.ProtocolState.UNKNOWN
import org.amnezia.vpn.protocol.VpnException
import org.amnezia.vpn.protocol.VpnStartException
import org.amnezia.vpn.protocol.Statistics
import org.amnezia.vpn.protocol.putStatistics
import org.amnezia.vpn.protocol.putStatus
import org.amnezia.vpn.util.LoadLibraryException
import org.amnezia.vpn.util.Log
import org.amnezia.vpn.util.Prefs
import org.amnezia.vpn.util.net.NetworkState
import org.amnezia.vpn.util.net.TrafficStats
import org.json.JSONArray
import org.json.JSONException
import org.json.JSONObject

private const val TAG = "AmneziaVpnService"

const val ACTION_DISCONNECT = "org.amnezia.vpn.action.disconnect"
const val ACTION_CONNECT = "org.amnezia.vpn.action.connect"
// Человек отказал в системном окне разрешения VPN (его показывает VpnRequestActivity по просьбе службы).
const val ACTION_VPN_PERMISSION_DENIED = "org.amnezia.vpn.action.vpnPermissionDenied"

const val MSG_VPN_CONFIG = "VPN_CONFIG"
const val MSG_ERROR = "ERROR"
const val MSG_SAVE_LOGS = "SAVE_LOGS"
const val MSG_CLIENT_NAME = "CLIENT_NAME"
const val MSG_SEND_STATE = "SEND_STATE"
const val MSG_DISCONNECT_REASON = "DISCONNECT_REASON"
// Причины, которые окно называет перед тем, как само снять туннель (Action.DISCONNECT_REASON). Числа те же, что в
// AndroidController (kDisconnectTimeout, kDisconnectDeadTunnel).
const val DISCONNECT_REASON_TIMEOUT = 1
const val DISCONNECT_REASON_DEAD_TUNNEL = 2
// Названная причина относится к отключению, которое приходит сразу за ней. Если оно не пришло, причина устаревает
// и к следующему отключению, уже от человека, не приписывается.
private const val DISCONNECT_REASON_VALID_MS = 5000L

const val AFTER_PERMISSION_CHECK = "AFTER_PERMISSION_CHECK"
private const val PREFS_CONFIG_KEY = "LAST_CONF"
private const val PREFS_SERVER_NAME = "LAST_SERVER_NAME"
private const val PREFS_SERVER_INDEX = "LAST_SERVER_INDEX"
// §5.7 NvoVPN failover: живость туннеля и переключение awg → VLESS(direct) → VLESS(CDN) живут в СЛУЖБЕ —
// Qt/C++ на Android в фоне спит и обрыв при свёрнутом приложении не ловит. Кандидаты (готовые vpnConfig-JSON)
// и параметры живости приходят от C++ в connect-JSON ключами nvo_candidates / nvo_liveness (см. AndroidController::start).
// Детектор: дельты UID-счётчиков (трафик к серверу, протокол-независимо; xray свою статистику не отдаёт)
// по выверенному критерию «шлём, ответа нет» + активный проб GET /api/v1/ping ЧЕРЕЗ туннель как подтверждение,
// чтобы не рвать живой awg в простое. Прежние v1 (C++) и v2 (здесь, сравнивал "amneziawg" с "awg") — снесены.
private const val NVO_CANDIDATES_KEY = "nvo_candidates"
private const val NVO_LIVENESS_KEY = "nvo_liveness"
const val MSG_PATH = "PATH"
const val MSG_SERVER_ID = "SERVER_ID"
private const val LIVENESS_ALIVE_RX = 1024L               // rx за интервал ≥ → жив
private const val LIVENESS_DEAD_TX = 4096L                // tx за интервал > без ответа → «шлём, ответа нет»
private const val LIVENESS_DEAD_SECONDS_SCREEN_ON = 10    // секунд подряд (экран вкл, интервал 1с)
private const val LIVENESS_DEAD_SECONDS_SCREEN_OFF = 45   // секунд подряд (экран выкл, интервал 15с)
private const val LIVENESS_INTERVAL_ON_MS = 1000L
private const val LIVENESS_INTERVAL_OFF_MS = 15000L
private const val LIVENESS_IDLE_PROBE_MS = 30000L         // плановый активный проб не реже чем раз в 30с (по настенным часам)
private const val LIVENESS_PROBE_TIMEOUT_MS = 5000
// Общий срок на всю пробу — столько, сколько раньше получал один адрес (соединение и ответ).
private const val LIVENESS_PROBE_TOTAL_MS = 2L * LIVENESS_PROBE_TIMEOUT_MS
// Через сколько без ответа к пробе подключается следующий адрес.
private const val LIVENESS_PROBE_STAGGER_MS = 1500L
// Сколько неудачных проб подряд делают туннель мёртвым и через сколько после неудачи идёт следующая проба.
private const val LIVENESS_FAILED_PROBES_TO_DEAD = 2
private const val LIVENESS_RECHECK_MS = 10000L
private const val LIVENESS_START_DELAY_MS = 3000L
private const val SWITCH_CONNECT_TIMEOUT_MS = 12000L
private const val SWITCH_PROBE_DELAY_MS = 2500L
private const val SWITCH_MAX_CYCLES = 3                   // полных перебора кандидатов за сессию
private const val TELEMETRY_QUEUE_MAX = 50
// Паузы перед повторными попытками отправить очередь событий. После снятия туннеля первая попытка тоже идёт после
// первой паузы: сеть устройства возвращается не сразу.
private val TELEMETRY_RETRY_PAUSES_MS = longArrayOf(3000L, 10000L, 30000L)
private const val TELEMETRY_NO_ANSWER = -1   // вместо кода ответа: сервер не ответил (сеть, срок)

private data class NvoCandidate(val path: String, val config: String)

private data class NvoLiveness(
    val pingUrls: List<String>,
    val apiBase: String,
    val token: String,
    val serverId: Int,
    var path: String
)
private const val STATISTICS_SENDING_TIMEOUT = 1000L
private const val TRAFFIC_STATS_UPDATE_TIMEOUT = 1000L
private const val DISCONNECT_TIMEOUT = 5000L
// Срок службы на подключение: от «подключается» до «подключено». Больше наибольшего срока, который ведёт окно
// (подсказка сервера для AmneziaWG — до 30 с), чтобы окно, когда оно есть, всегда успевало первым.
private const val CONNECT_DEADLINE_MS = 35000L
private const val CONNECT_DEADLINE_TICK_MS = 1000L
private const val STOP_SERVICE_TIMEOUT = 5000L

@SuppressLint("Registered")
open class AmneziaVpnService : VpnService() {

    private lateinit var mainScope: CoroutineScope
    private lateinit var connectionScope: CoroutineScope
    private var isServiceBound = false
    private var vpnProto: VpnProto? = null
    private var protocolState = MutableStateFlow(UNKNOWN)
    private var serverName: String? = null
    private var serverIndex: Int = -1

    private val isConnected
        get() = protocolState.value == CONNECTED

    private val isDisconnected
        get() = protocolState.value == DISCONNECTED

    private val isUnknown
        get() = protocolState.value == UNKNOWN

    private var connectionJob: Job? = null
    private var disconnectionJob: Job? = null
    private var trafficStatsUpdateJob: Job? = null
    private var statisticsSendingJob: Job? = null
    // §5.7 failover state (см. константы NVO_* выше)
    private var nvoCandidates: List<NvoCandidate> = emptyList()
    private var nvoLiveness: NvoLiveness? = null
    // 01.10.2026 (аудит M-9): сырые §5.7-данные последнего коннекта от C++ — чтобы при перерейсе дописать их
    // в конфиг кандидата, который сохраняется как LAST_CONF (иначе после перезагрузки с Always-on туннель
    // поднимался без живости и без запасных путей).
    private var nvoCandidatesJson: JSONArray? = null
    private var nvoLivenessJson: JSONObject? = null
    // 01.10.2026 (аудит M-8): протокол, под который запущена ЭТА служба (AwgService). Внутри неё при перерейсе
    // поднимается xray, но для UI и плитки она остаётся службой awg — иначе они искали туннель в XrayService.
    private var serviceProto: VpnProto? = null
    private var reconnectingAfterNetworkChange = false   // 01.10.2026: RECONNECTING по смене сети — не считать за новое подключение
    private var livenessJob: Job? = null
    private var switchJob: Job? = null
    private var connectDeadlineJob: Job? = null
    private var switching = false
    // Подключение, пришедшее во время остановки туннеля: ждёт её конца (connectToVpn, обработчик состояний).
    private var pendingConnectConfig: String? = null
    // Текущая попытка подключения уже объявляла «подключается», то есть разрешение VPN есть и запуск туннеля
    // начался. Нужно для клиента, который зарегистрировался позже (см. обработчик REGISTER_CLIENT).
    private var connectingDeclared = false
    // Туннель не удалось снять, и служба останавливается (ветка срока в beginDisconnect, прерванный перебор путей):
    // её процесс завершится через STOP_SERVICE_TIMEOUT. Новых подключений такая служба не начинает (connectToVpn).
    private var stoppingAfterFailedStop = false
    // Причина, которую окно назвало перед отключением, и когда (см. Action.DISCONNECT_REASON).
    private var windowDisconnectReason: String? = null
    private var windowDisconnectReasonAtMs = 0L
    // Итог попытки подключения для сервера. Попытка — один конфиг, пришедший службе (не путь перебора). У попытки
    // один итог: данные пошли (удачная проба либо tunnel_up дошёл до сервера), служба сама признала туннель мёртвым
    // (tunnel_dead, дальше перебор со своим исходом) либо connect_fail с причиной (см. failAttempt). attemptSettled —
    // итог уже есть, второго не будет; пока ни одной попытки не было, сообщать тоже не о чем. Поле — под замком
    // telemetryQueue: итог ставят и главный поток, и потоки ввода-вывода.
    private var attemptSettled = true
    // Попытка остановилась на системном окне разрешения VPN и ждёт ответа человека (см. connectToVpn).
    private var awaitingPermission = false
    // Конфиг, с которым пришла текущая попытка: к нему служба возвращается после перебора по сроку (см.
    // onConnectDeadline). deadlineSweepUsed — перебор по сроку в этой попытке уже был: он один на попытку, и срок
    // после него не взводится. deadlineSweep — такой перебор идёт сейчас.
    private var attemptConfig: String? = null
    private var deadlineSweepUsed = false
    private var deadlineSweep = false
    private var switchCycles = 0
    private var currentPath: String? = null
    private var connectStartedMs = 0L
    private var connectedAtMs = 0L
    // 21.12.2026: фаза для событий, как в настольном приложении. connect — с начала попытки туннель ещё не показал,
    // что несёт данные; session — данные уже шли (живой трафик по счётчикам, удачная проба либо удачный перерейс).
    // По ней сервер отличает первичный уход с AmneziaWG на запасной путь от обрыва посреди сессии.
    // Пишется и из цикла живости (поток ввода-вывода), поэтому @Volatile.
    @Volatile
    private var sessionProven = false
    private val telemetryQueue = ArrayDeque<JSONObject>()
    private var telemetryJob: Job? = null
    // Событие tunnel_up попытки, про которую ещё не известно, несёт ли туннель данные. Сервер считает tunnel_up
    // доказательством связи, поэтому такое событие может уйти только сквозь сам туннель: если попытка кончилась
    // раньше, чем прошла проба, оно убирается (см. dropUnprovenTunnelUp). Оба поля — под замком telemetryQueue.
    private var unprovenTunnelUp: JSONObject? = null
    // Убранные события, которые в тот миг отправлялись и в очереди не лежали: при неудаче отправки их не возвращаем.
    // Сравнение — по самому объекту (у JSONObject своего equals нет).
    private val droppedTunnelUps = HashSet<JSONObject>()
    private val appVersion: String by lazy(NONE) {
        try { packageManager.getPackageInfo(packageName, 0).versionName ?: "" } catch (e: Exception) { "" }
    }
    private lateinit var networkState: NetworkState
    private lateinit var trafficStats: TrafficStats
    private var controlReceiver: BroadcastReceiver? = null
    private var notificationStateReceiver: BroadcastReceiver? = null
    private var screenOnReceiver: BroadcastReceiver? = null
    private var screenOffReceiver: BroadcastReceiver? = null
    private val clientMessengers = ConcurrentHashMap<Messenger, IpcMessenger>()

    private val isActivityConnected
        get() = clientMessengers.any { it.value.name == ACTIVITY_MESSENGER_NAME }

    private val connectionExceptionHandler = CoroutineExceptionHandler { _, e ->
        connectionJob?.cancel()
        connectionJob = null
        disconnectionJob?.cancel()
        disconnectionJob = null
        // Запуск сорвался: итог попытки — до смены состояния, чтобы отправка после «отключено» его уже застала.
        // Сорвавшийся запасной путь итогом не станет: перебор начинается с tunnel_dead, а это уже итог попытки.
        failAttempt("engine_error:" + engineErrorCode(e))
        protocolState.value = DISCONNECTED
        when (e) {
            is IllegalArgumentException,
            is VpnStartException,
            is VpnException -> onError(e.message ?: e.toString())

            is JSONException,
            is BadConfigException -> onError("VPN config format error: ${e.message}")

            is LoadLibraryException -> onError("${e.message}. Caused: ${e.cause?.message}")

            is UnknownHostException -> onError("Unknown host")

            else -> throw e
        }
    }

    private val actionMessageHandler: Handler by lazy(NONE) {
        object : Handler(Looper.getMainLooper()) {
            override fun handleMessage(msg: Message) {
                val action = msg.extractIpcMessage<Action>()
                Log.d(TAG, "Handle action: $action")
                when (action) {
                    Action.REGISTER_CLIENT -> {
                        val clientName = msg.data.getString(MSG_CLIENT_NAME)
                        val messenger = IpcMessenger(msg.replyTo, clientName)
                        clientMessengers[msg.replyTo] = messenger
                        Log.d(TAG, "Messenger client '$clientName' was registered")
                        // Клиент просит текущее состояние вместе с регистрацией. Так делает окно, которое запустило
                        // службу с конфигом и только потом к ней привязалось: всё, что служба объявила до этой
                        // строки, ему не досталось — рассылка идёт только зарегистрированным, и «подключено»,
                        // объявленное раньше регистрации, окно не узнало бы никогда. Регистрация и снимок — один
                        // проход обработчика на главном потоке; сборщик состояний работает на нём же, поэтому
                        // между ними ничего не вклинится: смена состояния либо уже в снимке, либо уйдёт рассылкой
                        // после. Если значение сменилось, а сборщик его ещё не разослал, клиент получит его дважды —
                        // повтор одинакового состояния он отбрасывает сам.
                        if (msg.data.getBoolean(MSG_SEND_STATE, false)) {
                            // Идёт перебор по сроку, начатый без окна: между путями туннель снят, но для человека
                            // это одно подключение — клиент видит «подключается» и узнаёт про перебор так же, как
                            // узнал бы клиент, зарегистрированный с начала.
                            val state = if (deadlineSweep) CONNECTING else protocolState.value
                            // Снимок не говорит того, чего не скажет рассылка. Пока стоит отложенное подключение,
                            // служба снимает прежний туннель, чтобы сразу начать новый, и «отключено» клиентам не
                            // объявляет (см. обработчик состояний): клиент дождётся «подключается» рассылкой.
                            val stoppingForPendingConnect = pendingConnectConfig != null &&
                                (state == DISCONNECTING || state == DISCONNECTED)
                            if (state != UNKNOWN && !stoppingForPendingConnect) {
                                // Запуск туннеля начался и сорвался раньше, чем клиент зарегистрировался. Клиент,
                                // зарегистрированный с начала, увидел бы «подключается» и «отключено»; по этой паре
                                // приложение отличает сорвавшийся запуск AmneziaWG (и уходит на VLESS) от попытки,
                                // которая не началась вовсе (нет разрешения VPN). Отдаём ту же пару.
                                if (state == DISCONNECTED && connectingDeclared) {
                                    Log.d(TAG, "Send to '$clientName' the state it has missed: $CONNECTING")
                                    messenger.send { ServiceEvent.STATUS_CHANGED.packToMessage { putStatus(CONNECTING) } }
                                }
                                Log.d(TAG, "Send current state to '$clientName': $state")
                                messenger.send { ServiceEvent.STATUS_CHANGED.packToMessage { putStatus(state) } }
                                if (deadlineSweep) {
                                    messenger.send {
                                        ServiceEvent.PROTO_SWITCHING.packToMessage { putString(MSG_PATH, currentPath ?: "") }
                                    }
                                }
                            }
                        }
                        if (clientName == ACTIVITY_MESSENGER_NAME && isConnected) launchSendingStatistics()
                    }

                    Action.UNREGISTER_CLIENT -> {
                        clientMessengers.remove(msg.replyTo)?.let {
                            Log.d(TAG, "Messenger client '${it.name}' was unregistered")
                            if (it.name == ACTIVITY_MESSENGER_NAME) stopSendingStatistics()
                        }
                    }

                    Action.CONNECT -> {
                        cancelSwitch("user connect")
                        // Служба подключалась сама, без окна, и перебор по сроку уже был: она перебирает пути либо
                        // ждёт на первом. Запрос клиента важнее: туннель снимается, подключение начнётся сразу
                        // после остановки. Без этого запрос при «подключается» был бы пропущен (см. connectToVpn).
                        if (deadlineSweepUsed && protocolState.value == CONNECTING) beginDisconnect()
                        connect(msg.data.getString(MSG_VPN_CONFIG))
                    }

                    Action.DISCONNECT -> {
                        noteDisconnectCause()
                        disconnect("user disconnect")
                    }

                    Action.DISCONNECT_REASON -> {
                        windowDisconnectReason = when (msg.data.getInt(MSG_DISCONNECT_REASON, 0)) {
                            DISCONNECT_REASON_TIMEOUT -> "timeout"
                            DISCONNECT_REASON_DEAD_TUNNEL -> "dead_tunnel"
                            else -> null
                        }
                        windowDisconnectReasonAtMs = SystemClock.elapsedRealtime()
                        Log.d(TAG, "The application names the reason of the coming disconnect: $windowDisconnectReason")
                    }

                    Action.TUNNEL_DEAD -> {
                        // Окно сразу после подключения проверяет туннель своей пробой и узнаёт о мёртвом пути раньше
                        // сторожа живости (тому нужны две неудачные пробы подряд). Раньше окно в таком случае само
                        // снимало VPN, и до запасных путей дело не доходило. Теперь оно сообщает сюда, а перебор — тот
                        // же, что после обрыва посреди сессии. Исход такого перебора приложение показывает человеку
                        // само, поэтому при неудаче ему уходит PROTO_SWITCH_FAILED, а не общая ошибка.
                        if (isConnected && !switching && switchJob?.isActive != true) {
                            Log.i(TAG, "liveness: the application reports a dead tunnel (path=$currentPath)")
                            stopLivenessJob()
                            onTunnelDead("probe_fail", byApplication = true)
                        } else {
                            Log.d(TAG, "liveness: dead tunnel report ignored (state=${protocolState.value}, switching=$switching)")
                        }
                    }

                    Action.REQUEST_STATUS -> {
                        clientMessengers[msg.replyTo]?.let { clientMessenger ->
                            clientMessenger.send {
                                ServiceEvent.STATUS.packToMessage {
                                    putStatus(this@AmneziaVpnService.protocolState.value)
                                }
                            }
                        }
                    }

                    Action.NOTIFICATION_PERMISSION_GRANTED -> {
                        enableNotification()
                    }

                    Action.SET_SAVE_LOGS -> {
                        Log.saveLogs = msg.data.getBoolean(MSG_SAVE_LOGS)
                    }
                }
            }
        }
    }

    private val vpnServiceMessenger: Messenger by lazy(NONE) {
        Messenger(actionMessageHandler)
    }

    /**
     * Notification setup
     */
    private val foregroundServiceTypeCompat
        get() = when {
            Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE -> FOREGROUND_SERVICE_TYPE_SYSTEM_EXEMPTED
            Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q -> FOREGROUND_SERVICE_TYPE_MANIFEST
            else -> 0
        }

    private val serviceNotification: ServiceNotification by lazy(NONE) { ServiceNotification(this) }

    /**
     * Service overloaded methods
     */
    override fun onCreate() {
        super.onCreate()
        Log.d(TAG, "Create Amnezia VPN service")
        mainScope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
        connectionScope = CoroutineScope(SupervisorJob() + Dispatchers.IO + connectionExceptionHandler)
        loadServerData()
        launchProtocolStateHandler()
        networkState = NetworkState(this, ::reconnect)
        trafficStats = TrafficStats()
        registerBroadcastReceivers()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val isAlwaysOn = intent != null && intent.action == SERVICE_INTERFACE

        if (isAlwaysOn) {
            Log.d(TAG, "Start service via Always-on")
            connect()
        } else if (intent?.getBooleanExtra(AFTER_PERMISSION_CHECK, false) == true) {
            Log.d(TAG, "Start service after permission check")
            connect()
        } else {
            Log.d(TAG, "Start service")
            connect(intent?.getStringExtra(MSG_VPN_CONFIG))
        }
        ServiceCompat.startForeground(
            this, NOTIFICATION_ID,
            serviceNotification.buildNotification(serverName, vpnProto?.label, protocolState.value),
            foregroundServiceTypeCompat
        )
        return START_REDELIVER_INTENT
    }

    override fun onBind(intent: Intent?): IBinder? {
        Log.d(TAG, "onBind by $intent")
        if (intent?.action == SERVICE_INTERFACE) return super.onBind(intent)
        isServiceBound = true
        return vpnServiceMessenger.binder
    }

    override fun onUnbind(intent: Intent?): Boolean {
        Log.d(TAG, "onUnbind by $intent")
        if (intent?.action != SERVICE_INTERFACE) {
            if (clientMessengers.isEmpty()) {
                isServiceBound = false
                if (isUnknown || isDisconnected) stopService()
            }
        }
        return true
    }

    override fun onRebind(intent: Intent?) {
        Log.d(TAG, "onRebind by $intent")
        if (intent?.action != SERVICE_INTERFACE) {
            isServiceBound = true
        }
        super.onRebind(intent)
    }

    override fun onRevoke() {
        Log.d(TAG, "onRevoke")
        // Calls to onRevoke() method may not happen on the main thread of the process
        mainScope.launch {
            // Разрешение отозвали, пока данные ещё не шли (другое приложение VPN, настройки системы): это итог
            // попытки. У работавшего туннеля итог уже есть, и событие не ставится.
            failAttempt("engine_error:permission_revoked")
            disconnect("vpn permission revoked")
        }
    }

    override fun onDestroy() {
        Log.d(TAG, "Destroy service")
        unregisterBroadcastReceivers()
        // Отписка от событий сети — здесь, а не только в обработчике состояний: главный поток ниже занят до конца
        // отключения, и обработчик добирается до своей отписки уже после уничтожения службы, если добирается вовсе.
        networkState.unbindNetworkListener()
        // Службу уничтожает система: это не итог попытки, и неудачей подключения его не записываем.
        settleAttempt()
        runBlocking {
            disconnect("service destroyed")
            disconnectionJob?.join()
        }
        connectionScope.cancel()
        mainScope.cancel()
        super.onDestroy()
    }

    @MainThread
    private fun stopService() {
        Log.d(TAG, "Stop service")
        // the coroutine below will be canceled during the onDestroy call
        mainScope.launch {
            delay(STOP_SERVICE_TIMEOUT)
            Log.w(TAG, "Stop service timeout, kill process")
            Process.killProcess(Process.myPid())
        }
        // stopSelf() нужен всегда, и привязанной службе тоже: он снимает признак «запущена». Без него после
        // завершения процесса система подняла бы службу заново и повторила запуск — VPN вернулся бы после
        // «Отключить». Признаку isServiceBound здесь верить нельзя: окно при закрытии от службы не отписывается.
        stopSelf()
    }

    private fun registerBroadcastReceivers() {
        Log.d(TAG, "Register broadcast receivers")
        controlReceiver = registerBroadcastReceiver(
            arrayOf(ACTION_CONNECT, ACTION_DISCONNECT, ACTION_VPN_PERMISSION_DENIED), ContextCompat.RECEIVER_NOT_EXPORTED
        ) {
            it?.action?.let { action ->
                Log.v(TAG, "Broadcast request received: $action")
                when (action) {
                    ACTION_CONNECT -> connect()
                    ACTION_DISCONNECT -> { noteDisconnectCause(); disconnect("disconnect broadcast") }
                    ACTION_VPN_PERMISSION_DENIED -> onVpnPermissionDenied()
                    else -> Log.w(TAG, "Unknown action received: $action")
                }
            }
        }

        notificationStateReceiver = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            registerBroadcastReceiver(
                arrayOf(
                    NotificationManager.ACTION_NOTIFICATION_CHANNEL_BLOCK_STATE_CHANGED,
                    NotificationManager.ACTION_APP_BLOCK_STATE_CHANGED
                )
            ) {
                val state = it?.getBooleanExtra(NotificationManager.EXTRA_BLOCKED_STATE, false)
                Log.v(TAG, "Notification state changed: ${it?.action}, blocked = $state")
                if (state == false) {
                    enableNotification()
                } else {
                    disableNotification()
                }
            }
        } else null

        registerScreenStateBroadcastReceivers()
    }

    private fun registerScreenStateBroadcastReceivers() {
        if (serviceNotification.isNotificationEnabled()) {
            Log.d(TAG, "Register screen state broadcast receivers")
            screenOnReceiver = registerBroadcastReceiver(Intent.ACTION_SCREEN_ON) {
                if (isConnected && serviceNotification.isNotificationEnabled()) startTrafficStatsUpdateJob()
            }

            screenOffReceiver = registerBroadcastReceiver(Intent.ACTION_SCREEN_OFF) {
                stopTrafficStatsUpdateJob()
            }
        }
    }

    private fun unregisterScreenStateBroadcastReceivers() {
        Log.d(TAG, "Unregister screen state broadcast receivers")
        unregisterBroadcastReceiver(screenOnReceiver)
        unregisterBroadcastReceiver(screenOffReceiver)
        screenOnReceiver = null
        screenOffReceiver = null
    }

    private fun unregisterBroadcastReceivers() {
        Log.d(TAG, "Unregister broadcast receivers")
        unregisterBroadcastReceiver(controlReceiver)
        unregisterBroadcastReceiver(notificationStateReceiver)
        unregisterScreenStateBroadcastReceivers()
        controlReceiver = null
        notificationStateReceiver = null
    }

    /**
     * Methods responsible for processing VPN connection
     */
    private fun launchProtocolStateHandler() {
        mainScope.launch {
            // drop first default UNKNOWN state
            protocolState.drop(1).collect { protocolState ->
                Log.d(TAG, "Protocol state changed: $protocolState")

                // Туннель снят, а за время остановки пришло подключение: начинаем его сразу и не объявляем
                // «отключено» ни приложению, ни уведомлению — для человека это одно действие.
                if (protocolState == DISCONNECTED && startPendingConnect()) return@collect

                serviceNotification.updateNotification(serverName, vpnProto?.label, protocolState)

                clientMessengers.send {
                    ServiceEvent.STATUS_CHANGED.packToMessage {
                        putStatus(protocolState)
                    }
                }

                // 01.10.2026 (аудит M-8): в состояние для UI/плитки — протокол службы, а не текущего пути (после перерейса
                // внутри awg-службы vpnProto = XRAY, и приложение искало туннель в несуществующем XrayService).
                VpnStateStore.store { VpnState(protocolState, serverName, serverIndex, serviceProto ?: vpnProto) }

                when (protocolState) {
                    CONNECTED -> {
                        networkState.bindNetworkListener(mainScope)
                        if (isActivityConnected) launchSendingStatistics()
                        launchTrafficStatsUpdate()
                        onTunnelConnected()
                    }

                    DISCONNECTED -> {
                        cleanUpAfterTunnel()
                        // Туннель снялся, а итога у попытки нет: его не просили отключить, запуск не кончился
                        // исключением, срок не вышел. Так кончается AmneziaWG, когда его ядро остановилось до
                        // первого рукопожатия: состояние меняется без ошибки. Между путями перебора итог уже есть.
                        failAttempt("engine_error:other")
                        // Между путями перебора туннель тоже снимается — это не конец, очередь событий подождёт.
                        if (!switching) flushTelemetry(afterDisconnect = true)
                        if (!isServiceBound && !switching) stopService()
                    }

                    DISCONNECTING -> {
                        networkState.unbindNetworkListener()
                        stopTrafficStatsUpdateJob()
                        stopSendingStatistics()
                        stopLivenessJob()
                    }

                    RECONNECTING -> {
                        stopTrafficStatsUpdateJob()
                        stopSendingStatistics()
                        stopLivenessJob()
                    }

                    CONNECTING, UNKNOWN -> {}
                }
            }
        }
    }

    // Уборка за снятым туннелем: ветка DISCONNECTED обработчика состояний и запуск отложенного подключения.
    @MainThread
    private fun cleanUpAfterTunnel() {
        networkState.unbindNetworkListener()
        stopTrafficStatsUpdateJob()
        stopSendingStatistics()
        stopLivenessJob()
        reconnectingAfterNetworkChange = false
    }

    // Запускает подключение, отложенное на время остановки туннеля. true — подключение пошло (состояние CONNECTING);
    // false — отложенного нет либо оно сразу не удалось, и состояние DISCONNECTED надо обработать как обычно.
    @MainThread
    private fun startPendingConnect(): Boolean {
        val config = pendingConnectConfig ?: return false
        pendingConnectConfig = null
        Log.i(TAG, "Start the deferred connection")
        // Запрос мог прийти и посреди перебора путей (запуск службы, широковещательный запрос): он важнее перебора.
        cancelSwitch("deferred connect")
        cleanUpAfterTunnel()
        connectToVpn(config)
        return protocolState.value == CONNECTING
    }

    @MainThread
    private fun launchSendingStatistics() {
        if (isServiceBound && isConnected) {
            statisticsSendingJob = mainScope.launch {
                while (true) {
                    clientMessengers.send {
                        ServiceEvent.STATISTICS_UPDATE.packToMessage {
                            putStatistics(vpnProto?.protocol?.statistics ?: Statistics.EMPTY_STATISTICS)
                        }
                    }
                    delay(STATISTICS_SENDING_TIMEOUT)
                }
            }
        }
    }

    @MainThread
    private fun stopSendingStatistics() {
        statisticsSendingJob?.cancel()
    }

    @MainThread
    private fun enableNotification() {
        registerScreenStateBroadcastReceivers()
        serviceNotification.updateNotification(serverName, vpnProto?.label, protocolState.value)
        launchTrafficStatsUpdate()
    }

    @MainThread
    private fun disableNotification() {
        unregisterScreenStateBroadcastReceivers()
        stopTrafficStatsUpdateJob()
    }

    @MainThread
    private fun launchTrafficStatsUpdate() {
        stopTrafficStatsUpdateJob()
        if (isConnected &&
            serviceNotification.isNotificationEnabled() &&
            getSystemService<PowerManager>()?.isInteractive != false
        ) {
            Log.v(TAG, "Launch traffic stats update")
            trafficStats.reset()
            startTrafficStatsUpdateJob()
        }
    }

    @MainThread
    private fun startTrafficStatsUpdateJob() {
        if (trafficStatsUpdateJob == null && trafficStats.isSupported()) {
            Log.d(TAG, "Start traffic stats update")
            trafficStatsUpdateJob = mainScope.launch {
                while (true) {
                    trafficStats.getSpeed().let { speed ->
                        if (isConnected) {
                            serviceNotification.updateSpeed(speed)
                        }
                    }
                    delay(TRAFFIC_STATS_UPDATE_TIMEOUT)
                }
            }
        }
    }

    /**
     * §5.7: failover внутри службы. Данные (кандидаты/параметры) — из connect-JSON, см. parseNvoExtras().
     */
    private fun parseNvoExtras(config: JSONObject) {
        val cands: JSONArray? = config.optJSONArray(NVO_CANDIDATES_KEY)
        val live: JSONObject? = config.optJSONObject(NVO_LIVENESS_KEY)
        // Конфиг без §5.7-данных (кандидат при свитче, старый C++) — состояние не трогаем.
        if (cands == null && live == null) return
        nvoCandidatesJson = cands
        nvoLivenessJson = live
        nvoCandidates = buildList {
            if (cands != null) for (i in 0 until cands.length()) {
                val o = cands.optJSONObject(i) ?: continue
                val path = o.optString("path"); val cfg = o.optString("config")
                if (path.isNotEmpty() && cfg.isNotEmpty()) add(NvoCandidate(path, cfg))
            }
        }
        nvoLiveness = live?.let { l ->
            NvoLiveness(
                pingUrls = buildList {
                    val a = l.optJSONArray("ping_urls")
                    if (a != null) for (i in 0 until a.length()) a.optString(i).takeIf { it.isNotEmpty() }?.let { add(it) }
                },
                apiBase = l.optString("api_base"),
                token = l.optString("token"),
                serverId = l.optInt("server_id", -1),
                path = l.optString("path", "awg")
            )
        }
        currentPath = nvoLiveness?.path
        // 01.10.2026: при перерейсе конфиг кандидата теперь несёт те же §5.7-данные и проходит здесь снова —
        // счётчик циклов перерейса не сбрасываем, иначе предел SWITCH_MAX_CYCLES не работал бы.
        if (!switching) switchCycles = 0
        Log.d(TAG, "nvo extras: path=$currentPath candidates=${nvoCandidates.map { it.path }} " +
            "ping=${nvoLiveness?.pingUrls?.size ?: 0} server=${nvoLiveness?.serverId}")
    }

    @MainThread
    private fun onTunnelConnected() {
        if (switching) return   // свитчер сам дождётся CONNECTED, проверит пробом и перезапустит живость
        if (reconnectingAfterNetworkChange) {
            // Туннель пережил смену сети: время подключения и счётчики не трогаем, только возобновляем живость.
            reconnectingAfterNetworkChange = false
            startLivenessJob()
            return
        }
        connectedAtMs = SystemClock.elapsedRealtime()
        val live = nvoLiveness
        if (live != null) {
            // 01.10.2026 (аудит A-21): сервер отвергал ~21 % событий (422) — значения вне его пределов (ms ≤ 3 600 000, alive_s ≤ 604 800).
            val ms = if (connectStartedMs > 0) (connectedAtMs - connectStartedMs).coerceIn(0L, 3_600_000L).toInt() else 0
            val up = event("tunnel_up") { put("proto", currentPath); put("server_id", live.serverId); put("ms", ms) }
            synchronized(telemetryQueue) { unprovenTunnelUp = up }
            queueTelemetry(up)
        }
        startLivenessJob()
        flushTelemetry()
    }

    @MainThread
    private fun startLivenessJob() {
        stopLivenessJob()
        val live = nvoLiveness ?: return
        if (live.pingUrls.isEmpty()) return
        val uid = Process.myUid()
        Log.d(TAG, "liveness: start (path=$currentPath)")
        livenessJob = connectionScope.launch {
            var lastRx = android.net.TrafficStats.getUidRxBytes(uid)
            var lastTx = android.net.TrafficStats.getUidTxBytes(uid)
            val counters = lastRx >= 0 && lastTx >= 0
            if (!counters) Log.w(TAG, "liveness: UID traffic counters unsupported — probe-only mode")
            var deadSeconds = 0
            var failedProbes = 0          // неудачных проб подряд
            var deadReason = ""           // с чего началось подозрение: причина для события tunnel_dead
            var deviceOffline = false     // у устройства нет своей сети: туннель не пробуем и не судим
            // Активный проб — по НАСТЕННЫМ часам: последний проб был >LIVENESS_IDLE_PROBE_MS назад.
            // (Раньше таймер сбрасывался любым tx-всплеском → тихо-мёртвый туннель, который клиент
            //  безуспешно долбит малым трафиком, мог не пробиться вовсе. Теперь всплески его не сбивают.)
            var lastProbeMs = SystemClock.elapsedRealtime()
            delay(LIVENESS_START_DELAY_MS)
            while (isActive) {
                val screenOn = getSystemService<PowerManager>()?.isInteractive != false
                val intervalMs = if (screenOn) LIVENESS_INTERVAL_ON_MS else LIVENESS_INTERVAL_OFF_MS
                delay(intervalMs)
                if (!isConnected || switching) continue
                var suspect = false
                if (counters) {
                    val rx = android.net.TrafficStats.getUidRxBytes(uid)
                    val tx = android.net.TrafficStats.getUidTxBytes(uid)
                    val dRx = rx - lastRx; val dTx = tx - lastTx
                    lastRx = rx; lastTx = tx
                    // Критерий выверен на macOS/iOS/Android v1: у мёртвого туннеля rx капает крохами
                    // (ретрансмиты), поэтому смотрим на СООТНОШЕНИЕ rx/tx, а не на факт роста rx.
                    if (dRx >= LIVENESS_ALIVE_RX && dRx * 10 >= dTx) {
                        deadSeconds = 0
                        sessionProven = true
                        // Видим живой трафик — сдвигаем плановый проб. Но пока есть неудачная проба без повторной,
                        // счётчикам не верим: назначенную повторную пробу они не отменяют и неудачу не снимают — её
                        // снимает только удачная проба. На путях VLESS трафик самой пробы идёт по петле внутри
                        // службы и попадает в оба счётчика: он выглядел бы «живым» и стирал бы первую неудачу,
                        // так что туннель не объявлялся бы мёртвым никогда.
                        if (failedProbes == 0) lastProbeMs = SystemClock.elapsedRealtime()
                    } else if (dTx > LIVENESS_DEAD_TX) {
                        deadSeconds += (intervalMs / 1000).toInt()     // шлём, ответа нет
                    }
                    val limit = if (screenOn) LIVENESS_DEAD_SECONDS_SCREEN_ON else LIVENESS_DEAD_SECONDS_SCREEN_OFF
                    suspect = deadSeconds >= limit
                }
                // Плановый проб (настенные часы): ловит и «тихую смерть» без исходящего трафика.
                val dueProbe = SystemClock.elapsedRealtime() - lastProbeMs >= LIVENESS_IDLE_PROBE_MS
                if (!suspect && !dueProbe) continue
                // Своей сети у устройства нет (лифт, режим полёта, пауза при смене сети): молчание туннеля — не его
                // вина. Не пробуем и неудач не считаем; вернётся сеть — проверка начнётся заново.
                if (!hasUnderlyingInternet()) {
                    if (!deviceOffline) Log.i(TAG, "liveness: the device has no network, the tunnel is not judged")
                    deviceOffline = true
                    deadSeconds = 0
                    failedProbes = 0
                    lastProbeMs = SystemClock.elapsedRealtime()
                    continue
                }
                if (deviceOffline) {
                    deviceOffline = false
                    Log.i(TAG, "liveness: the device network is back")
                }
                // Подтверждение активным пробом ЧЕРЕЗ туннель (сокет службы не protect()-ится → идёт в tun).
                lastProbeMs = SystemClock.elapsedRealtime()
                if (probeTunnel(live.pingUrls)) { deadSeconds = 0; failedProbes = 0; sessionProven = true; keepTunnelUp(); continue }
                if (!isConnected || switching) continue
                // Сеть устройства могла пропасть за время пробы — такая неудача не в счёт.
                if (!hasUnderlyingInternet()) {
                    deadSeconds = 0
                    failedProbes = 0
                    continue
                }
                // Одной неудачной пробы мало: короткий провал связи проваливает и её. Раньше это прощала сама
                // длительность пробы (минуты); теперь у пробы общий срок, поэтому туннель считается мёртвым после
                // LIVENESS_FAILED_PROBES_TO_DEAD неудач подряд, а следующая проба идёт через LIVENESS_RECHECK_MS.
                if (failedProbes == 0) deadReason = if (suspect) "rx_stall" else "probe_fail"
                if (++failedProbes < LIVENESS_FAILED_PROBES_TO_DEAD) {
                    Log.i(TAG, "liveness: probe failed ($failedProbes of $LIVENESS_FAILED_PROBES_TO_DEAD), next probe in ${LIVENESS_RECHECK_MS}ms")
                    deadSeconds = 0
                    lastProbeMs = SystemClock.elapsedRealtime() - LIVENESS_IDLE_PROBE_MS + LIVENESS_RECHECK_MS
                    continue
                }
                Log.w(TAG, "liveness: tunnel dead (path=$currentPath, $deadReason)")
                withContext(Dispatchers.Main.immediate) { onTunnelDead(deadReason) }
                return@launch
            }
        }
    }

    // Есть ли у устройства своя сеть: не VPN, с выходом в интернет и не приостановленная. Пока её нет, молчание
    // туннеля — не вина пути через VPN. Подтверждения сети системой (NET_CAPABILITY_VALIDATED) не требуем: там, где
    // проверочный адрес системы недоступен, сети не подтверждаются никогда, и сторож перестал бы судить туннель
    // вовсе. Случай «сеть значится, но не работает» прикрывает правило двух неудачных проб подряд.
    // Если узнать не удалось, считаем, что сеть есть: сторожа живости это не выключает.
    @Suppress("DEPRECATION")   // allNetworks: другого способа получить сети сразу, без подписки, нет
    private fun hasUnderlyingInternet(): Boolean = try {
        val cm = getSystemService<ConnectivityManager>()
        cm?.allNetworks?.any { network ->
            val caps = cm.getNetworkCapabilities(network)
            caps != null && !caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN) &&
                caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET) &&
                caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_SUSPENDED)
        } ?: true
    } catch (e: Exception) {
        Log.w(TAG, "liveness: cannot read the device networks: ${e.javaClass.simpleName}")
        true
    }

    @MainThread
    private fun stopLivenessJob() {
        livenessJob?.cancel()
        livenessJob = null
    }

    // Проба туннеля: GET по ping-адресам до первого ответа 2xx, с общим сроком на ожидание.
    // Раньше адреса шли строго по очереди, а поиск имени через мёртвый туннель сроком соединения не ограничен: он
    // ждал 50–75 с на адрес, и обрыв обнаруживался через минуты. Теперь первый адрес спрашивается сразу, каждый
    // следующий подключается, если за LIVENESS_PROBE_STAGGER_MS ответа нет или предыдущий ответил отказом; на живом
    // туннеле запросов столько же, сколько было. Блокирующий поиск имени отменить нельзя, поэтому срок стоит на
    // ожидании: опоздавшие пробы досиживают в своих потоках, их итог уже никто не ждёт.
    private suspend fun probeTunnel(urls: List<String>): Boolean {
        if (urls.isEmpty()) return false
        val results = Channel<Boolean>(urls.size)
        val probes = mutableListOf<Job>()
        try {
            val alive = withTimeoutOrNull(LIVENESS_PROBE_TOTAL_MS) {
                var started = 0
                var finished = 0
                var ok = false
                while (!ok && finished < urls.size) {
                    if (started < urls.size) {
                        val u = urls[started++]
                        probes += connectionScope.launch { results.trySend(probeUrl(u)) }
                    }
                    // Ждём итог любой запущенной пробы; пока запущены не все адреса — не дольше шага.
                    val result = if (started < urls.size) {
                        withTimeoutOrNull(LIVENESS_PROBE_STAGGER_MS) { results.receive() }
                    } else {
                        results.receive()
                    }
                    if (result != null) {
                        finished++
                        ok = result
                    }
                }
                ok
            }
            if (alive == null) Log.w(TAG, "probe: no answer in ${LIVENESS_PROBE_TOTAL_MS}ms")
            return alive ?: false
        } finally {
            // Занятый блокирующим вызовом поток это не прервёт, но не начатая проба уже не начнётся.
            probes.forEach { it.cancel() }
        }
    }

    // Один GET через туннель: 2xx/204 — жив. Блокирует поток до ответа, ошибки или своих сроков.
    private fun probeUrl(u: String): Boolean = try {
        val conn = URL(u).openConnection() as HttpURLConnection
        conn.connectTimeout = LIVENESS_PROBE_TIMEOUT_MS
        conn.readTimeout = LIVENESS_PROBE_TIMEOUT_MS
        conn.instanceFollowRedirects = false
        conn.useCaches = false
        conn.setRequestProperty("Cache-Control", "no-cache")
        val code = conn.responseCode
        conn.disconnect()
        if (code !in 200..299) Log.w(TAG, "probe $u -> HTTP $code")
        code in 200..299
    } catch (e: Exception) {
        Log.w(TAG, "probe $u failed: ${e.javaClass.simpleName}: ${e.message}")
        false
    }

    // byApplication — о мёртвом туннеле сообщило приложение (Action.TUNNEL_DEAD), а не сторож живости.
    @MainThread
    private fun onTunnelDead(reason: String, byApplication: Boolean = false) {
        val live = nvoLiveness ?: return
        // 01.10.2026 (аудит A-21): без подключения (connectedAtMs == 0) получался аптайм устройства → сервер отвечал 422.
        val aliveS = if (connectedAtMs > 0) ((SystemClock.elapsedRealtime() - connectedAtMs) / 1000).coerceIn(0L, 604_800L).toInt() else 0
        // Фаза — на момент обрыва; она же идёт во все события перерейса, который за ним последует.
        val phase = if (sessionProven) "session" else "connect"
        // tunnel_dead — итог попытки со стороны службы: отключение, которое придёт следом, второго итога не даст.
        settleAttempt()
        // Туннель умер, а его tunnel_up до сервера не дошёл и пробой не подтверждён: на сервер он уйти не должен.
        // От фазы не зависит: счётчики трафика для tunnel_up не доказательство (см. keepTunnelUp).
        dropUnprovenTunnelUp()
        queueTelemetry(event("tunnel_dead") {
            put("proto", currentPath); put("server_id", live.serverId); put("alive_s", aliveS); put("reason", reason)
            put("phase", phase)
        })
        val next = nvoCandidates.filter { it.path != currentPath }
        if (next.isEmpty() || switchCycles >= SWITCH_MAX_CYCLES) {
            Log.w(TAG, "liveness: no candidates to switch (cycles=$switchCycles)")
            if (!byApplication) onError("Соединение потеряно, резервных каналов нет")
            // Туннель признан мёртвым, и сторож живости на этом закончил работу. Оставлять туннель поднятым
            // нельзя: в системе VPN значился включённым, данные не шли, окно показывало ошибку, а «Подключить» не
            // действовало — connectToVpn выходит при состоянии CONNECTED. Снимаем туннель, как после неудачи всех
            // запасных путей в switchTo.
            beginDisconnect()
            // Приложению об исходе сообщаем, когда туннель снят: получив сообщение, оно может сразу просить другой
            // сервер. Задача запускается после beginDisconnect(): mainScope исполняет её начало сразу, на месте,
            // и ждать она должна уже новую задачу остановки.
            if (byApplication) {
                mainScope.launch {
                    disconnectionJob?.join()
                    notifySwitchFailed()
                }
            }
            return
        }
        switchJob = mainScope.launch { switchTo(next, phase, byApplication) }
    }

    // Перебор, начатый по сообщению приложения, кончился ничем. Зовётся после снятия туннеля.
    @MainThread
    private fun notifySwitchFailed() {
        Log.i(TAG, "switch: no path came up, the clients are told")
        clientMessengers.send { ServiceEvent.PROTO_SWITCH_FAILED.packToMessage() }
    }

    @MainThread
    private fun cancelSwitch(why: String) {
        if (switchJob != null || switching) Log.d(TAG, "switch cancelled: $why")
        switchJob?.cancel()
        switchJob = null
        switching = false
        deadlineSweep = false
        stopLivenessJob()
    }

    // Последовательный перерейс по кандидатам: рвём мёртвый туннель → поднимаем следующий → подтверждаем пробом.
    // Всё внутри ОДНОЙ службы/процесса (xray грузится в awg-процесс) — VpnService не пересоздаётся.
    // afterDeadline — перебор начат по сроку службы, без окна (см. onConnectDeadline). Он не идёт в счёт предела
    // SWITCH_MAX_CYCLES: предел отведён обрывам посреди сессии. Если ни один путь не поднялся, а окна так и нет,
    // служба не останавливается, а возвращается на первый путь попытки и ждёт на нём.
    @MainThread
    private suspend fun switchTo(cands: List<NvoCandidate>, phase: String, byApplication: Boolean, afterDeadline: Boolean = false) {
        if (switching) return
        switching = true
        if (!afterDeadline) switchCycles++
        stopLivenessJob()
        clientMessengers.send { ServiceEvent.PROTO_SWITCHING.packToMessage { putString(MSG_PATH, currentPath ?: "") } }
        val live = nvoLiveness
        try {
            for (c in cands) {
                val started = SystemClock.elapsedRealtime()
                Log.i(TAG, "switch: $currentPath -> ${c.path}")
                disconnectForSwitch()
                if (!isDisconnected) {
                    Log.w(TAG, "switch: tunnel did not stop, abort")
                    break
                }
                // За время остановки пришёл запрос на подключение (он отложен, см. connectToVpn): он важнее перебора.
                // Его запустит обработчик состояний на DISCONNECTED; перебор только уступает дорогу. Без этого исход
                // зависел от того, кто проснётся первым: connect() кандидата стирал отложенную конфигурацию.
                if (pendingConnectConfig != null) {
                    Log.i(TAG, "switch: a connect request is waiting, the switch gives way")
                    return
                }
                // 01.10.2026 (аудит M-9): в LAST_CONF уходит конфиг кандидата — дописываем в него кандидатов и параметры
                // живости (с путём кандидата), чтобы после перезагрузки с Always-on служба подняла этот же путь
                // С живостью и запасными каналами, а не «голый» xray без сторожа.
                val toConnect = try {
                    val cj = nvoCandidatesJson
                    val lj = nvoLivenessJson
                    if (cj != null && lj != null) {
                        JSONObject(c.config).apply {
                            put(NVO_CANDIDATES_KEY, cj)
                            put(NVO_LIVENESS_KEY, JSONObject(lj.toString()).put("path", c.path))
                        }.toString()
                    } else c.config
                } catch (e: Exception) {
                    Log.w(TAG, "switch: cannot merge nvo extras into candidate config: ${e.message}")
                    c.config
                }
                connect(toConnect)  // сохранится как LAST_CONF: после рестарта поднимется этот же путь
                val up = try {
                    withTimeout(SWITCH_CONNECT_TIMEOUT_MS) { protocolState.first { it == CONNECTED || it == DISCONNECTED } }
                    isConnected
                } catch (e: TimeoutCancellationException) {
                    false
                }
                val ok = up && withContext(Dispatchers.IO) {
                    delay(SWITCH_PROBE_DELAY_MS)
                    probeTunnel(live?.pingUrls ?: emptyList())
                }
                val ms = (SystemClock.elapsedRealtime() - started).coerceIn(0L, 3_600_000L).toInt()
                queueTelemetry(event("switch") {
                    put("proto", currentPath); put("to", c.path); put("server_id", live?.serverId ?: -1); put("ms", ms); put("ok", ok)
                    put("phase", phase)
                })
                if (ok) {
                    sessionProven = true   // запасной путь прошёл пробу — данные идут
                    currentPath = c.path
                    live?.path = c.path
                    switching = false
                    Log.i(TAG, "switch: OK -> ${c.path} in ${ms}ms")
                    clientMessengers.send {
                        ServiceEvent.PROTO_SWITCHED.packToMessage {
                            putString(MSG_PATH, c.path); putInt(MSG_SERVER_ID, live?.serverId ?: -1)
                        }
                    }
                    serviceNotification.updateNotification(serverName, vpnProto?.label, protocolState.value)
                    startLivenessJob()
                    flushTelemetry()
                    return
                }
                Log.w(TAG, "switch: ${c.path} failed (up=$up)")
            }
            queueTelemetry(event("connect_fail") {
                put("proto", currentPath); put("server_id", live?.serverId ?: -1); put("reason", "all_candidates_failed")
                put("phase", phase)
            })
            disconnectForSwitch()
            val first = attemptConfig
            if (afterDeadline && first != null && isDisconnected && !isActivityConnected) {
                // Исходный конфиг попытки, а не последний запасной путь: он же снова ложится в LAST_CONF, и после
                // перезагрузки служба начнёт с него. Это не новая попытка: итог у неё уже есть, срок не взводится.
                // События перебора остаются в очереди и уйдут, когда туннель поднимется либо будет снят.
                // За время последней остановки пришёл запрос на подключение (он отложен, см. connectToVpn): он важнее
                // возврата, и connect() ниже стёр бы его. Как и в цикле, перебор уступает; запрос запустит обработчик
                // состояний. События перебора остаются в очереди.
                if (pendingConnectConfig != null) {
                    Log.i(TAG, "switch: a connect request is waiting, no return to the first path")
                    return
                }
                Log.i(TAG, "switch: no path came up and there is no window, back to the first path to wait")
                connect(first)
                return
            }
            if (byApplication) {
                // О мёртвом туннеле сообщило приложение: исход оно покажет человеку само (в «Авто» молча попросит
                // другой сервер), общая ошибка поверх этого не нужна. Туннель к этому месту уже снят.
                notifySwitchFailed()
            } else {
                onError("Соединение потеряно: ни один резервный канал не поднялся. Нажмите «Подключить».")
            }
            // Обработчик состояний очередь событий здесь не отправил: для него перебор ещё шёл.
            flushTelemetry(afterDisconnect = true)
            // Туннель так и не снялся: stopVpn вернулся, а состояние DISCONNECTED не пришло — после прерванного
            // перебора либо после последней остановки, когда не поднялся ни один путь. Дальше — как при таком же
            // исходе обычного отключения: останавливаем службу. Иначе состояние остаётся DISCONNECTING, и ни
            // «Отключить», ни «Подключить» уже ничего не делают.
            if (protocolState.value == DISCONNECTING) {
                Log.w(TAG, "switch: tunnel did not stop, stopping the service")
                pendingConnectConfig = null
                stoppingAfterFailedStop = true
                stopService()
            }
        } finally {
            // Отменённый перебор свои признаки не трогает: их уже сбросил cancelSwitch(), а пока этот перебор
            // досиживал отмену (проба через туннель не прерывается), мог начаться следующий.
            if (coroutineContext[Job]?.isCancelled != true) {
                switching = false
                deadlineSweep = false
                switchJob = null
            }
        }
    }

    // Снятие туннеля между путями. Сама остановка идёт общей задачей beginDisconnect() и потому переживает отмену
    // перебора: раньше перебор снимал туннель в своей сопрограмме, и отмена между «состояние = DISCONNECTING»
    // и stopVpn() оставляла туннель поднятым, а состояние — DISCONNECTING навсегда. Служба посреди перебора
    // живёт: по сроку её останавливает только отключение не из перебора (см. beginDisconnect()).
    @MainThread
    private suspend fun disconnectForSwitch() {
        beginDisconnect()
        disconnectionJob?.join()
    }

    /**
     * Телеметрия сессий → POST /api/v1/connection/event (sanctum). Очередь: события копятся и уходят,
     * когда туннель заведомо жив (после CONNECTED/успешного свитча) — иначе POST уйдёт в мёртвый туннель.
     * 29.12.2026: и после того, как туннель снят насовсем, — обычной сетью. Раньше события подключения, которое
     * кончилось неудачей (мёртвый путь, ни один запасной не поднялся), оставались в очереди до следующего
     * подключения, а если служба завершалась раньше — пропадали. Если сервер не ответил, отправка повторяется.
     * Событие, которое сервер отверг насовсем, из очереди выбрасывается: раньше оно оставалось первым и запирало
     * за собой все остальные, пока очередь не переполнялась.
     */
    private fun event(name: String, fill: JSONObject.() -> Unit): JSONObject =
        JSONObject().apply { put("event", name); put("app", appVersion); fill() }

    private fun queueTelemetry(ev: JSONObject) {
        synchronized(telemetryQueue) {
            if (telemetryQueue.size >= TELEMETRY_QUEUE_MAX) telemetryQueue.removeFirst()
            telemetryQueue.addLast(ev)
        }
    }

    // Проба сквозь туннель прошла: tunnel_up этой попытки остаётся в очереди насовсем и уйдёт, как остальные
    // события. Счётчики трафика сюда не ведут: на путях VLESS трафик самой пробы идёт по петле внутри службы и
    // попадает в оба счётчика, так что «живыми» они бывают и у туннеля, который данных не несёт.
    private fun keepTunnelUp() {
        synchronized(telemetryQueue) { unprovenTunnelUp = null; attemptSettled = true }
    }

    // У попытки есть итог, и это не connect_fail.
    private fun settleAttempt() {
        synchronized(telemetryQueue) { attemptSettled = true }
    }

    // Попытка кончилась без рабочего туннеля: ставит connect_fail, если итога у попытки ещё нет. Без параметров
    // живости (их не было в конфиге) сообщать некому и нечем. Неподтверждённый tunnel_up этой попытки убирают
    // отправка после снятия туннеля и начало следующей попытки. Причины:
    // engine_error:<код> — запуск сорвался либо разрешение VPN отозвали; user_cancel — отключил человек;
    // timeout и dead_tunnel — туннель сняло окно (срок ожидания; его проба не прошла). Фаза всегда connect: итог
    // есть только у попытки, в которой данные ещё не шли. Зовётся с главного потока и из обработчика сбоев запуска.
    private fun failAttempt(reason: String) {
        val live = nvoLiveness ?: return
        synchronized(telemetryQueue) {
            if (attemptSettled) return
            attemptSettled = true
        }
        // Сколько длилась попытка: отмена на первой секунде и отмена после долгого ожидания — разные случаи.
        // Пределы те же, что у tunnel_up: за ними сервер событие отвергает.
        val ms = if (connectStartedMs > 0) (SystemClock.elapsedRealtime() - connectStartedMs).coerceIn(0L, 3_600_000L).toInt() else 0
        Log.i(TAG, "The connection attempt failed: $reason after $ms ms (path=$currentPath)")
        queueTelemetry(event("connect_fail") {
            put("proto", currentPath); put("server_id", live.serverId); put("reason", reason); put("phase", "connect")
            put("ms", ms)
        })
    }

    // Человек отказал в системном окне разрешения VPN: попытка, которая ждала ответа, получает итог no_permission.
    // Туннель не запускался и снимать нечего, поэтому очередь отправляется сразу, обычной сетью. Отказ, которого
    // никто не ждал (попытки не было либо она уже пошла дальше), ничего не даёт. Если служба к этому мигу
    // остановилась — её запускали без окна приложения, — сообщение до неё не дойдёт, и итога не будет.
    @MainThread
    private fun onVpnPermissionDenied() {
        if (!awaitingPermission) return
        awaitingPermission = false
        synchronized(telemetryQueue) { attemptSettled = false }   // попытка ждала ответа, и вот он
        failAttempt("no_permission")
        flushTelemetry(afterDisconnect = true)
    }

    // Короткий код сбоя запуска для сервера: без текста ошибки и адресов.
    private fun engineErrorCode(e: Throwable): String = when {
        e is BadConfigException || e is JSONException -> "config"
        e is VpnStartException && e.message?.contains("permission not granted or revoked") == true -> "permission_revoked"
        e is VpnStartException -> "start"
        else -> "other"
    }

    // Убирает неотправленный tunnel_up попытки, в которой данные так и не пошли. Чужие события не трогает: в поле
    // лежит только событие текущей попытки, и оно снимается, как только прошла проба или событие дошло до сервера.
    // Если событие сейчас отправляется (в очереди его нет), отправка при неудаче его не вернёт.
    private fun dropUnprovenTunnelUp() {
        synchronized(telemetryQueue) {
            val up = unprovenTunnelUp ?: return
            unprovenTunnelUp = null
            if (!telemetryQueue.remove(up)) droppedTunnelUps.add(up)
            Log.d(TAG, "telemetry: tunnel_up is dropped, the tunnel carried no data")
        }
    }

    // afterDisconnect = false — туннель поднят: первая попытка сразу, сквозь него. true — туннель снят насовсем:
    // отправка идёт обычной сетью, и первая попытка тоже после паузы. Повторы прекращаются, когда состояние туннеля
    // сменилось: очередь уйдёт следующим вызовом — после снятия туннеля либо когда новый туннель поднимется.
    // Очередь живёт в памяти службы: если служба завершится раньше, неотправленное пропадёт, как и раньше.
    @MainThread
    private fun flushTelemetry(afterDisconnect: Boolean = false) {
        // Туннель снят, а данные по нему так и не пошли: дальше очередь уходит обычной сетью, и tunnel_up этой
        // попытки дошёл бы до сервера как доказательство связи, которой не было.
        if (afterDisconnect) dropUnprovenTunnelUp()
        val live = nvoLiveness ?: return
        if (live.token.isEmpty() || live.apiBase.isEmpty()) return
        if (synchronized(telemetryQueue) { telemetryQueue.isEmpty() }) return
        val expected = if (afterDisconnect) DISCONNECTED else CONNECTED
        telemetryJob?.cancel()   // прежние попытки больше не нужны: очередь одна, её забирает новая отправка
        telemetryJob = connectionScope.launch {
            if (!afterDisconnect && drainTelemetry(live)) return@launch
            for (pauseMs in TELEMETRY_RETRY_PAUSES_MS) {
                delay(pauseMs)
                if (protocolState.value != expected) return@launch
                if (drainTelemetry(live)) return@launch
            }
            Log.w(TAG, "telemetry: the queue is not sent, the server does not answer")
        }
    }

    // Отправляет очередь по порядку. Событие, которое сервер отверг насовсем (ответ 4xx, кроме 408 и 429), из
    // очереди выбрасывается: при повторе ответ будет тем же, а оставленное первым, оно не давало бы уйти остальным.
    // true — повторять незачем: очередь пуста, либо сервер ответил временным отказом (5xx, 408, 429; событие
    // остаётся первым в очереди до следующей отправки, как раньше), либо эту отправку уже сменила следующая.
    // false — сервер не ответил: сеть ещё не вернулась или туннель не несёт данные, позже стоит повторить.
    private suspend fun drainTelemetry(live: NvoLiveness): Boolean {
        while (true) {
            if (coroutineContext[Job]?.isCancelled == true) return true
            val ev = synchronized(telemetryQueue) { telemetryQueue.removeFirstOrNull() } ?: return true
            val code = postTelemetry(live, ev)
            if (code in 200..299) {
                // Дошло сквозь туннель — значит, данные идут; убирать это событие больше незачем.
                synchronized(telemetryQueue) {
                    if (ev === unprovenTunnelUp) { unprovenTunnelUp = null; attemptSettled = true }
                    droppedTunnelUps.remove(ev)
                }
                continue
            }
            if (code in 400..499 && code != 408 && code != 429) {
                Log.w(TAG, "telemetry: the server refused the event '${ev.optString("event")}' with code $code, the event is dropped")
                synchronized(telemetryQueue) {
                    if (ev === unprovenTunnelUp) { unprovenTunnelUp = null; attemptSettled = true }
                    droppedTunnelUps.remove(ev)
                }
                continue
            }
            // Событие, убранное за время отправки (dropUnprovenTunnelUp), в очередь не возвращаем.
            synchronized(telemetryQueue) {
                if (!droppedTunnelUps.remove(ev)) telemetryQueue.addFirst(ev)
            }
            return code != TELEMETRY_NO_ANSWER
        }
    }

    // Код ответа сервера либо TELEMETRY_NO_ANSWER.
    private fun postTelemetry(live: NvoLiveness, ev: JSONObject): Int = try {
        val conn = URL(live.apiBase + "/connection/event").openConnection() as HttpURLConnection
        conn.requestMethod = "POST"
        conn.connectTimeout = 6000
        conn.readTimeout = 6000
        conn.instanceFollowRedirects = false
        conn.setRequestProperty("Authorization", "Bearer " + live.token)
        conn.setRequestProperty("Content-Type", "application/json")
        conn.setRequestProperty("Accept", "application/json")
        conn.doOutput = true
        conn.outputStream.use { it.write(ev.toString().toByteArray()) }
        val code = conn.responseCode
        conn.disconnect()
        code
    } catch (e: Exception) {
        Log.w(TAG, "telemetry: ${e.javaClass.simpleName}: ${e.message}")
        TELEMETRY_NO_ANSWER
    }

    @MainThread
    private fun stopTrafficStatsUpdateJob() {
        Log.d(TAG, "Stop traffic stats update")
        trafficStatsUpdateJob?.cancel()
        trafficStatsUpdateJob = null
    }

    @MainThread
    private fun connect(vpnConfig: String? = null) {
        if (vpnConfig == null) {
            connectToVpn(Prefs.load(PREFS_CONFIG_KEY))
        } else {
            Prefs.save(PREFS_CONFIG_KEY, vpnConfig)
            connectToVpn(vpnConfig)
        }
    }

    @MainThread
    private fun connectToVpn(vpnConfig: String) {
        if (isConnected || protocolState.value == CONNECTING) return

        // Туннель снять не удалось, служба останавливается, её процесс вот-вот завершится: подключение, начатое
        // сейчас, погибло бы вместе с ним. Следующее «Подключить» придёт уже в новую службу.
        if (stoppingAfterFailedStop) {
            Log.w(TAG, "Connect is ignored: the service is stopping after a failed tunnel stop")
            return
        }

        // Туннель ещё снимают: подключение ждёт конца остановки (обработчик состояний, DISCONNECTED). Раньше оно
        // начиналось сразу и переписывало протокол и задачу подключения, а задача остановки читала эти поля позже:
        // она отменяла уже новое подключение и останавливала новый протокол, а старый туннель при смене протокола
        // оставался поднятым. Из нескольких запросов выполняется последний.
        if (protocolState.value == DISCONNECTING) {
            Log.i(TAG, "Connect is deferred until the tunnel is stopped")
            pendingConnectConfig = vpnConfig
            connectingDeclared = false   // новая попытка: «подключается» она объявит, когда начнётся
            return
        }
        pendingConnectConfig = null
        connectingDeclared = false

        Log.d(TAG, "Start VPN connection")

        val config = parseConfigToJson(vpnConfig)
        saveServerData(config)
        if (config == null) {
            onError("Invalid VPN config")
            protocolState.value = DISCONNECTED
            return
        }

        try {
            vpnProto = VpnProto.get(config.getString("protocol"))
        } catch (e: Exception) {
            onError("Invalid VPN config: ${e.message}")
            protocolState.value = DISCONNECTED
            return
        }
        // 01.10.2026 (аудит M-8): протокол службы фиксируем по первому (не свитч-) коннекту; кандидат xray при перерейсе
        // его не меняет — UI и плитка продолжают биндиться к этой же службе.
        if (!switching || serviceProto == null) serviceProto = vpnProto

        // §5.7: кандидаты failover + параметры живости из connect-JSON (если есть — это новый коннект от C++).
        parseNvoExtras(config)
        if (!switching) {
            sessionProven = false   // новая попытка, а не перерейс: туннель ещё ничего не показал
            // Прежний туннель сняли ради этой попытки (другой сервер), и отправки после снятия не было: его
            // неподтверждённый tunnel_up иначе ушёл бы сквозь новый, живой туннель.
            dropUnprovenTunnelUp()
            // У новой попытки итога ещё нет.
            synchronized(telemetryQueue) { attemptSettled = false }
            awaitingPermission = false
            attemptConfig = vpnConfig
            deadlineSweepUsed = false
        }
        connectStartedMs = SystemClock.elapsedRealtime()

        // Разрешение VPN проверяем ДО того, как объявить «подключается». Раньше порядок был обратный: служба
        // объявляла «подключается» и тут же «отключено», а сама показывала системное окно разрешения. Приложение
        // принимало эту пару за сорвавшуюся попытку AmneziaWG и уходило на VLESS при открытом окне разрешения;
        // следом окно разрешения показывала уже служба VLESS. Теперь «подключается» означает одно: разрешение есть,
        // запуск туннеля начался. После «Разрешить» служба запускается заново и объявляет его как обычно.
        if (!checkPermission()) {
            // Туннель не запускался: попытка ждёт ответа человека в системном окне разрешения. «Отключено» ниже —
            // не сорвавшийся запуск, и итогом попытки его считать нельзя (иначе каждая новая установка давала бы
            // ложную неудачу). После «Разрешить» подключение придёт заново, новой попыткой; при отказе итог
            // поставит onVpnPermissionDenied().
            settleAttempt()
            awaitingPermission = true
            protocolState.value = DISCONNECTED
            return
        }

        connectingDeclared = true
        protocolState.value = CONNECTING
        // У запасного пути при переборе срок свой (SWITCH_CONNECT_TIMEOUT_MS): этот срок перебор не трогает. После
        // перебора по сроку срок не взводится — ни для запасных путей, ни при возврате на первый путь: иначе
        // получился бы круг «срок, перебор, возврат».
        if (!deadlineSweepUsed) armConnectDeadline()

        // Что ждать и что запускать, фиксируем здесь, в главном потоке: поля к моменту исполнения могут измениться.
        val stopJob = disconnectionJob
        val protoToStart = vpnProto
        connectionJob = connectionScope.launch {
            stopJob?.join()

            protoToStart?.protocol?.let { protocol ->
                protocol.initialize(applicationContext, protocolState, ::onError)
                protocol.startVpn(config, Builder(), ::protect)
            }
        }
    }

    // Определяет, кто просит снять туннель: окно по причине, названной только что, либо человек, — и, если у попытки
    // ещё нет итога, ставит его: user_cancel, timeout или dead_tunnel. Работающий туннель (данные шли) и перебор
    // путей, начатый службой, итог уже имеют: их отключение события не даёт. Причина нигде не хранится, поэтому
    // отзыв разрешения и уничтожение службы, которые снимают туннель без этой функции, чужую причину не получат.
    // Окно присылает
    // отключение дважды — сообщением и широковещательным запросом (второй на случай, когда связь со службой
    // потеряна), а причину забирает первое из них; чтобы второе не записало «человек» поверх, запрос, пришедший
    // при уже начатом или законченном отключении, ничего не меняет.
    @MainThread
    private fun noteDisconnectCause() {
        val fresh = SystemClock.elapsedRealtime() - windowDisconnectReasonAtMs <= DISCONNECT_REASON_VALID_MS
        val named = if (fresh) windowDisconnectReason else null
        windowDisconnectReason = null
        if (isUnknown || isDisconnected || protocolState.value == DISCONNECTING) return
        val cause = named ?: "user"
        Log.i(TAG, "Disconnect is requested, cause: $cause")
        failAttempt(if (cause == "user") "user_cancel" else cause)
    }

    // Отключение по внешней причине: сообщение приложения, широковещательный запрос (кнопка уведомления), отзыв
    // разрешения VPN, уничтожение службы. Перебор запасных путей отменяется на всех этих путях: иначе, пока он
    // сам снимает туннель, запрос терялся (состояние уже DISCONNECTING), а в остальное время перебор принимал
    // отключение за неудачу пути и поднимал следующий.
    @MainThread
    private fun disconnect(why: String) {
        if (pendingConnectConfig != null) {
            Log.i(TAG, "Deferred connection dropped: $why")
            pendingConnectConfig = null
        }
        cancelSwitch(why)
        beginDisconnect()
        // Отключение пришлось на паузу между путями перебора: туннель уже снят, смены состояния не будет, и
        // обработчик состояний очередь событий не отправит.
        if (isDisconnected) flushTelemetry(afterDisconnect = true)
    }

    // Срок службы на подключение. Раньше «подключается» могло длиться сколько угодно: срок вело только окно и только
    // для AmneziaWG, а без окна (автозапуск системой) и у остальных протоколов запуск, застрявший до «подключено»,
    // не кончался ничем. По сроку попытка получает итог timeout, клиентам службы уходит ошибка, туннель снимается.
    // В срок идёт только время, когда у устройства есть сеть: без сети туннель и не может подняться, а снять его
    // значило бы оставить человека без VPN, который поднялся бы сам, как только сеть вернётся (телефон только что
    // включили, VPN запущен системой). Каждый раз, когда сети нет, отсчёт начинается заново — полный срок от её
    // появления. Срок относится к той попытке, которая его взвела: новая попытка взводит свой и отменяет прежний;
    // попытка, которая уже не «подключается», и перебор путей его не замечают.
    @MainThread
    private fun armConnectDeadline() {
        connectDeadlineJob?.cancel()
        connectDeadlineJob = mainScope.launch {
            var withNetworkMs = 0L
            var networkBefore = hasUnderlyingInternet()
            while (withNetworkMs < CONNECT_DEADLINE_MS) {
                delay(CONNECT_DEADLINE_TICK_MS)
                if (protocolState.value != CONNECTING || switching) return@launch
                // Шаг идёт в счёт, только если сеть была и в его начале, и в конце: срок не короче полного.
                val networkNow = hasUnderlyingInternet()
                withNetworkMs = if (networkBefore && networkNow) withNetworkMs + CONNECT_DEADLINE_TICK_MS else 0L
                networkBefore = networkNow
            }
            onConnectDeadline()
        }
    }

    // Срок вышел. Окно приложения есть — попытка кончается: итог timeout, ошибка клиентам, туннель снят; что делать
    // дальше, решают окно и человек. Окна нет (службу запустила система либо плитка) — останавливаться нельзя:
    // человек ждёт, что VPN поднимется сам. Есть другие пути — служба пробует их тем же перебором, что после обрыва:
    // tunnel_dead с причиной connect_timeout, дальше события перебора. Других путей нет — служба ждёт дальше, как
    // ждала всегда: сеть может быть без интернета (гостевой Wi-Fi до входа на его странице), и туннель поднимется,
    // когда интернет появится. Итог в этом случае не ставится.
    @MainThread
    private fun onConnectDeadline() {
        if (isActivityConnected) {
            Log.w(TAG, "The tunnel did not come up in $CONNECT_DEADLINE_MS ms with the network present, the attempt is stopped")
            failAttempt("timeout")
            onError("Connection timeout")
            beginDisconnect()
            return
        }
        val live = nvoLiveness
        val next = nvoCandidates.filter { it.path != currentPath }
        if (live == null || next.isEmpty()) {
            Log.w(TAG, "The tunnel did not come up in $CONNECT_DEADLINE_MS ms; no window and no other paths, the service keeps waiting")
            return
        }
        Log.w(TAG, "The tunnel did not come up in $CONNECT_DEADLINE_MS ms and there is no window: trying the other paths")
        deadlineSweepUsed = true
        deadlineSweep = true
        settleAttempt()   // итог попытки со стороны службы, как при tunnel_dead
        queueTelemetry(event("tunnel_dead") {
            // alive_s — ноль явно: туннель не поднимался, а connectedAtMs мог остаться от прошлого подключения.
            put("proto", currentPath); put("server_id", live.serverId); put("alive_s", 0); put("reason", "connect_timeout")
            put("phase", "connect")
        })
        switchJob = mainScope.launch { switchTo(next, "connect", byApplication = false, afterDeadline = true) }
    }

    // Одна задача остановки туннеля на оба случая — отключение и перебор путей (disconnectForSwitch()).
    @MainThread
    private fun beginDisconnect() {
        if (isUnknown || isDisconnected || protocolState.value == DISCONNECTING) return

        Log.d(TAG, "Stop VPN connection")

        protocolState.value = DISCONNECTING

        // Что останавливать, фиксируем здесь, в главном потоке: когда задача дойдёт до дела, поля могут описывать
        // уже следующее подключение.
        val jobToCancel = connectionJob
        val protoToStop = vpnProto
        connectionJob = null

        disconnectionJob = connectionScope.launch {
            jobToCancel?.cancelAndJoin()

            protoToStop?.protocol?.stopVpn()

            try {
                withTimeout(DISCONNECT_TIMEOUT) {
                    // Ждём подтверждения остановки: состояние ушло из DISCONNECTING. После синхронного stopVpn() это
                    // значит одно из двух: туннель снят (DISCONNECTED) либо состояние уже переписал следующий шаг —
                    // обработчик состояний запустил отложенное подключение (CONNECTING). Раньше ждали именно
                    // DISCONNECTED: если следующий шаг успевал первым, задача его уже не видела и ждала весь срок,
                    // а отложенное подключение ждало её и начиналось на DISCONNECT_TIMEOUT позже. Если остановка
                    // не подтверждена, состояние остаётся DISCONNECTING и срок срабатывает, как раньше.
                    protocolState.first { it != DISCONNECTING }
                }
            } catch (e: TimeoutCancellationException) {
                Log.w(TAG, "Disconnect timeout")
                // Службу по сроку останавливаем, только если туннель снимали насовсем: посреди перебора путей она
                // должна жить. Проверка состояния — на случай, если оно успело смениться, пока решение шло
                // в главный поток. Признак switching меняется только в главном потоке — там и принимаем решение.
                mainScope.launch {
                    if (!switching && protocolState.value == DISCONNECTING) {
                        // Туннель не снялся: отложенное подключение поверх него не запускаем, новых не начинаем.
                        pendingConnectConfig = null
                        stoppingAfterFailedStop = true
                        stopService()
                    } else {
                        Log.w(TAG, "Disconnect timeout: service kept alive (switching=$switching, state=${protocolState.value})")
                    }
                }
            }
        }
    }

    @MainThread
    private fun reconnect() {
        if (!isConnected) return

        Log.d(TAG, "Reconnect VPN")

        // 01.10.2026: смена сети → RECONNECTING → CONNECTED; это не новое подключение, телеметрию tunnel_up не шлём
        // (на дребезжащей мобильной сети уходило по 9 событий за 2 секунды).
        reconnectingAfterNetworkChange = true
        protocolState.value = RECONNECTING

        connectionJob = connectionScope.launch {
            vpnProto?.protocol?.reconnectVpn(Builder(), ::protect)
        }
    }

    /**
     * Utils methods
     */
    private fun onError(msg: String) {
        Log.e(TAG, msg)
        mainScope.launch {
            clientMessengers.send {
                ServiceEvent.ERROR.packToMessage {
                    putString(MSG_ERROR, msg)
                }
            }
        }
    }

    private fun parseConfigToJson(vpnConfig: String): JSONObject? =
        if (vpnConfig.isBlank()) {
            null
        } else {
            try {
                JSONObject(vpnConfig)
            } catch (e: JSONException) {
                onError("Invalid VPN config json format: ${e.message}")
                null
            }
        }

    private fun saveServerData(config: JSONObject?) {
        serverName = config?.opt("description") as String?
        serverIndex = config?.opt("serverIndex") as Int? ?: -1
        Log.d(TAG, "Save server data: ($serverIndex, $serverName)")
        Prefs.save(PREFS_SERVER_NAME, serverName)
        Prefs.save(PREFS_SERVER_INDEX, serverIndex)
    }

    private fun loadServerData() {
        serverName = Prefs.load<String>(PREFS_SERVER_NAME).ifBlank { null }
        if (serverName != null) serverIndex = Prefs.load(PREFS_SERVER_INDEX)
        Log.d(TAG, "Load server data: ($serverIndex, $serverName)")
    }

    private fun checkPermission(): Boolean =
        if (prepare(applicationContext) != null) {
            Intent(this, VpnRequestActivity::class.java).apply {
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                putExtra(EXTRA_PROTOCOL, vpnProto)
            }.also {
                startActivity(it)
            }
            false
        } else {
            true
        }

    companion object {
        fun isRunning(context: Context, processName: String): Boolean =
            context.getSystemService<ActivityManager>()!!.runningAppProcesses.any {
                it.processName == processName && it.importance <= IMPORTANCE_FOREGROUND_SERVICE
            }
    }
}
