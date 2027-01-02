#ifndef ANDROID_CONTROLLER_H
#define ANDROID_CONTROLLER_H

#include <QJniObject>
#include <QPixmap>

#include "core/protocols/vpnProtocol.h"

using namespace amnezia;

class AndroidController : public QObject
{
    Q_OBJECT

public:
    explicit AndroidController();
    static AndroidController *instance();

    bool initialize();

    // keep synchronized with org.amnezia.vpn.protocol.ProtocolState
    enum class ConnectionState
    {
        DISCONNECTED,
        CONNECTED,
        CONNECTING,
        DISCONNECTING,
        RECONNECTING,
        UNKNOWN
    };

    ErrorCode start(const QJsonObject &vpnConfig);
    void stop();
    void reportTunnelDead();   // 29.12.2026: проба окна не прошла — служба переходит к следующему пути
    // 02.01.2027: окно снимает туннель само и перед этим называет службе причину; без неё служба считает, что
    // отключить попросил человек. Числа те же, что в службе (DISCONNECT_REASON_TIMEOUT, DISCONNECT_REASON_DEAD_TUNNEL).
    static constexpr int kDisconnectTimeout = 1;      // срок ожидания подключения вышел
    static constexpr int kDisconnectDeadTunnel = 2;   // «подключено», но проба окна сквозь туннель не прошла
    void noteDisconnectReason(int reason);
    void resetLastServer(int serverIndex);
    void saveFile(const QString &fileName, const QString &data);
    QString openFile(const QString &filter);
    int getFd(const QString &fileName);
    void closeFd();
    QString getFileName(const QString &uri);
    bool isCameraPresent();
    bool isOnTv();
    bool isEdgeToEdgeEnabled();
    int getStatusBarHeight();
    int getNavigationBarHeight();
    void startQrReaderActivity();
    void setSaveLogs(bool enabled);
    void exportLogsFile(const QString &fileName);
    void clearLogs();
    void setScreenshotsEnabled(bool enabled);
    void setNavigationBarColor(unsigned int color);
    void minimizeApp();
    // NvoVPN: открыть системный экран VPN-настроек (там Always-on VPN = KillSwitch на Android).
    void openVpnSettings();
    QJsonArray getAppList();
    QPixmap getAppIcon(const QString &package, QSize *size, const QSize &requestedSize);
    bool isNotificationPermissionGranted();
    void requestNotificationPermission();
    bool requestAuthentication();
    void sendTouch(float x, float y);

    static bool initLogging();
    static void messageHandler(QtMsgType type, const QMessageLogContext &context, const QString &message);

signals:
    void connectionStateChanged(Vpn::ConnectionState state);
    void status(ConnectionState state);
    void serviceDisconnected();
    void serviceError();
    void vpnPermissionRejected();
    void notificationStateChanged();
    void vpnStateChanged(ConnectionState state);
    void statisticsUpdated(quint64 rxBytes, quint64 txBytes);
    void protoSwitching();                          // §5.7: служба начала перерейс пути (awg→VLESS…)
    void protoSwitched(QString path, int serverId); // §5.7: перерейс удался: "vless-direct"|"vless-cdn"
    void protoSwitchFailed();                       // 29.12.2026: перебор в службе кончился ничем, VPN снят
    void fileOpened(QString uri);
    void configImported(QString config);
    void deepLinkReceived(QString url);   // nvovpn://login?code=... из браузера
    void importConfigFromOutside(QString config);
    void initConnectionState(Vpn::ConnectionState state);
    void statusResynced(Vpn::ConnectionState state);   // 29.12.2026: ответ службы о состоянии вне первичного ожидания
    void authenticationResult(bool result);
    void imeInsetsChanged(int heightDp);
    void systemBarsInsetsChanged(int navBarHeightDp, int statusBarHeightDp);
    void activityPaused();
    void activityResumed();

private:
    bool isWaitingStatus = true;

    static jclass log;
    static jmethodID logDebug;
    static jmethodID logInfo;
    static jmethodID logWarning;
    static jmethodID logError;
    static jmethodID logFatal;

    void qtAndroidControllerInitialized();

    static Vpn::ConnectionState convertState(ConnectionState state);
    static QString textConnectionState(ConnectionState state);

    // JNI functions called by Android
    static void onStatus(JNIEnv *env, jobject thiz, jint stateCode);
    static void onServiceDisconnected(JNIEnv *env, jobject thiz);
    static void onServiceError(JNIEnv *env, jobject thiz);
    static void onVpnPermissionRejected(JNIEnv *env, jobject thiz);
    static void onNotificationStateChanged(JNIEnv *env, jobject thiz);
    static void onVpnStateChanged(JNIEnv *env, jobject thiz, jint stateCode);
    static void onStatisticsUpdate(JNIEnv *env, jobject thiz, jlong rxBytes, jlong txBytes);
    static void onProtoSwitching(JNIEnv *env, jobject thiz);
    static void onProtoSwitched(JNIEnv *env, jobject thiz, jstring path, jint serverId);
    static void onProtoSwitchFailed(JNIEnv *env, jobject thiz);
    static void onConfigImported(JNIEnv *env, jobject thiz, jstring data);
    static void onDeepLink(JNIEnv *env, jobject thiz, jstring url);
    static void onFileOpened(JNIEnv *env, jobject thiz, jstring uri);
    static void onAuthResult(JNIEnv *env, jobject thiz, jboolean result);
    static bool decodeQrCode(JNIEnv *env, jobject thiz, jstring data);
    static void onImeInsetsChanged(JNIEnv *env, jobject thiz, jint heightDp);
    static void onSystemBarsInsetsChanged(JNIEnv *env, jobject thiz, jint navBarHeightDp, jint statusBarHeightDp);
    static void onActivityPaused(JNIEnv *env, jobject thiz);
    static void onActivityResumed(JNIEnv *env, jobject thiz);

    template <typename Ret, typename ...Args>
    static auto callActivityMethod(const char *methodName, const char *signature, Args &&...args);
    template <typename ...Args>
    static void callActivityMethod(const char *methodName, const char *signature, Args &&...args);
};

#endif // ANDROID_CONTROLLER_H
