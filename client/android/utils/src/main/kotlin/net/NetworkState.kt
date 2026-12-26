package org.amnezia.vpn.util.net

import android.content.Context
import android.net.ConnectivityManager
import android.net.ConnectivityManager.NetworkCallback
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkCapabilities.NET_CAPABILITY_INTERNET
import android.net.NetworkCapabilities.NET_CAPABILITY_VALIDATED
import android.net.NetworkRequest
import android.os.Build
import android.os.Handler
import androidx.core.content.getSystemService
import kotlin.LazyThreadSafetyMode.NONE
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import org.amnezia.vpn.util.Log

private const val TAG = "NetworkState"
private const val BIND_ATTEMPTS = 300
private const val BIND_RETRY_DELAY = 1000L

class NetworkState(
    private val context: Context,
    private val onNetworkChange: () -> Unit
) {
    private var currentNetwork: Network? = null
    private var validated: Boolean = false

    // Подписка, зарегистрированная в системе сейчас (null — подписки нет).
    private var activeCallback: NetworkCallback? = null

    // Регистрация, которая ещё идёт: на Android 11 и более ранних она может повторяться до BIND_ATTEMPTS раз.
    private var registration: Job? = null

    private val handler: Handler by lazy(NONE) {
        Handler(context.mainLooper)
    }

    private val connectivityManager: ConnectivityManager by lazy(NONE) {
        context.getSystemService<ConnectivityManager>()!!
    }

    private val networkRequest: NetworkRequest by lazy(NONE) {
        NetworkRequest.Builder()
            .addCapability(NET_CAPABILITY_INTERNET)
            .build()
    }

    // На каждую регистрацию — свой объект подписки: события объекта, который уже отписан, не должны менять
    // состояние следующей подписки.
    private fun newCallback(): NetworkCallback =
        object : NetworkCallback() {
            override fun onAvailable(network: Network) {
                Log.v(TAG, "onAvailable: $network")
            }

            override fun onCapabilitiesChanged(network: Network, networkCapabilities: NetworkCapabilities) {
                Log.v(TAG, "onCapabilitiesChanged: $network, $networkCapabilities")
                if (activeCallback === this) checkNetworkState(network, networkCapabilities)
            }

            private fun checkNetworkState(network: Network, networkCapabilities: NetworkCapabilities) {
                if (currentNetwork == null) {
                    currentNetwork = network
                    validated = networkCapabilities.hasCapability(NET_CAPABILITY_VALIDATED)
                } else {
                    if (currentNetwork != network) {
                        currentNetwork = network
                        validated = false
                    }
                    if (!validated) {
                        validated = networkCapabilities.hasCapability(NET_CAPABILITY_VALIDATED)
                        if (validated) onNetworkChange()
                    }
                }
            }

            override fun onBlockedStatusChanged(network: Network, blocked: Boolean) {
                Log.v(TAG, "onBlockedStatusChanged: $network, $blocked")
            }

            override fun onLost(network: Network) {
                Log.v(TAG, "onLost: $network")
            }
        }

    // Вызывать из главного потока; [scope] тоже должен работать в главном потоке — на нём же приходят события
    // подписки (handler), поэтому поля класса не требуют блокировок.
    // Регистрация идёт отдельной задачей: на Android 11 и более ранних она может ждать до BIND_ATTEMPTS секунд, и
    // раньше это ожидание останавливало обработчик состояний службы, а окончательный отказ завершал процесс
    // непойманным исключением. Теперь отказ только записывается в журнал: VPN работает, но смену сети служба не
    // заметит до следующего CONNECTED, когда регистрация повторится.
    fun bindNetworkListener(scope: CoroutineScope) {
        if (activeCallback != null || registration?.isActive == true) return
        Log.d(TAG, "Bind network listener")
        registration = scope.launch {
            val callback = newCallback()
            var attemptCount = 0
            while (true) {
                try {
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                        connectivityManager.registerBestMatchingNetworkCallback(networkRequest, callback, handler)
                    } else {
                        connectivityManager.requestNetwork(networkRequest, callback, handler)
                    }
                    activeCallback = callback
                    return@launch
                } catch (e: SecurityException) {
                    // Android 11 bug: https://issuetracker.google.com/issues/175055271
                    val transient = Build.VERSION.SDK_INT < Build.VERSION_CODES.S &&
                        e.message?.startsWith("Package android does not belong to") == true
                    if (!transient || ++attemptCount > BIND_ATTEMPTS) {
                        Log.e(TAG, "Failed to bind network listener, giving up: $e")
                        return@launch
                    }
                    Log.w(TAG, "Failed to bind network listener (attempt $attemptCount): $e")
                    // Ожидание стоит в обработчике, а не в теле try: исключение отмены из delay() (отписка,
                    // остановка службы) соседний обработчик RuntimeException не перехватит.
                    delay(BIND_RETRY_DELAY)
                } catch (e: RuntimeException) {
                    // Например, превышен предел подписок одного приложения.
                    Log.e(TAG, "Failed to bind network listener, giving up: $e")
                    return@launch
                }
            }
        }
    }

    fun unbindNetworkListener() {
        registration?.cancel()
        registration = null
        val callback = activeCallback ?: return
        Log.d(TAG, "Unbind network listener")
        activeCallback = null
        currentNetwork = null
        validated = false
        try {
            connectivityManager.unregisterNetworkCallback(callback)
        } catch (e: IllegalArgumentException) {
            Log.w(TAG, "Network callback was already removed: $e")
        }
    }
}
