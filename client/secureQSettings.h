#ifndef SECUREQSETTINGS_H
#define SECUREQSETTINGS_H

#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QRecursiveMutex>
#include <QObject>
#include <QSet>
#include <QSettings>

#include <memory>

#include "../client/3rd/qtkeychain/qtkeychain/keychain.h"

class QEventLoop;
class QTimer;
class SecureKeyLoader;
struct SecureKeyLoaderLink;

// 03.12.2026: работа приложения больше не зависит от того, когда ответит системное хранилище ключей
// (Windows Credential Manager, Android KeyStore, Keychain на iOS/macOS) и ответит ли вообще.
//  * Ключ шифрования добывается асинхронно; на Windows и Android — в отдельном потоке (там обращение к
//    хранилищу — синхронный вызов системы).
//  * Чтение шифруемого значения ждёт хранилище не дольше keyWaitBudgetMs и только один раз за запуск
//    (сохранённый вход при старте); не дождались — возвращается пустое значение, как при отсутствии ключа.
//  * Запись шифруемого значения не ждёт вовсе: пока ключа нет, значение живёт в памяти (isWritePending)
//    и записывается само, когда хранилище ответит. Открытым текстом такие значения на диск не пишутся.
//  * Новый ключ создаётся, только когда хранилище ответило «записи нет» или явной ошибкой (после одной
//    повторной попытки чтения), но не пока оно молчит: иначе медленное хранилище стоило бы человеку
//    ранее сохранённого входа.
class SecureQSettings : public QObject
{
    Q_OBJECT

public:
    explicit SecureQSettings(const QString &organization, const QString &application = QString(),
                             QObject *parent = nullptr, bool enableEncryption = true);
    ~SecureQSettings() override;

    QVariant value(const QString &key, const QVariant &defaultValue = QVariant()) const;
    void setValue(const QString &key, const QVariant &value);
    void remove(const QString &key);

    // Значение шифруемого ключа пока только в памяти: ключ шифрования из системного хранилища ещё не получен.
    bool isWritePending(const QString &key) const;

    QByteArray backupAppConfig() const;
    bool restoreAppConfig(const QByteArray &json);

    void clearSettings();

    // Переключатель для проверки на стенде — переменная окружения NVOVPN_KEYCHAIN_TEST (только настольные
    // системы): «delay=<мс>» — каждое обращение к системному хранилищу ключей задерживается, затем выполняется
    // по-настоящему; «fail» — каждое обращение сразу возвращает ошибку, в хранилище ничего не пишется; можно
    // вместе через запятую. Читается один раз за процесс, в настройки не пишется. Возвращает описание
    // включённого режима или пустую строку.
    static QString keychainTestModeDescription();
    // Если переключатель включён — пишет об этом строку в журнал (вызывать сразу после открытия журнала).
    static void announceKeychainTestMode();

signals:
    // Ключ шифрования получен из системного хранилища после того, как его не дождались: чтение уже вернуло
    // пустое значение или запись осталась отложенной. Отложенные записи к этому моменту сохранены.
    void encryptionKeyArrived();

private:
    enum class KeyState { NotRequested, Loading, Ready, Failed };

    QByteArray encryptText(const QByteArray &value) const;
    QByteArray decryptText(const QByteArray &ba) const;

    bool encryptionRequired() const;

    bool ensureEncKey(bool mayWait) const;      // m_mutex захвачен
    void beginKeyLoad() const;                  // m_mutex захвачен, любой поток
    void startKeyLoad();                        // поток объекта
    void applyLoadedKey(bool ok, const QByteArray &key, const QByteArray &iv, const QStringList &messages); // поток объекта
    void noteKeyWanted() const;                 // m_mutex захвачен, любой поток
    void armKeyRetryTimer(bool soon);           // поток объекта
    bool keyWanted() const;                     // m_mutex захвачен
    void writeEncrypted(const QString &key, const QVariant &value); // m_mutex захвачен, ключ получен
    void flushPendingWrites();                  // m_mutex захвачен, ключ получен

    QSettings m_settings;

    mutable QHash<QString, QVariant> m_cache;

    QStringList encryptedKeys; // encode only key listed here
    // only this fields need for backup
    QStringList m_fieldsToBackup = {
        "Conf/", "Servers/",
    };

    mutable QByteArray m_key;
    mutable QByteArray m_iv;

    const QByteArray magicString { "EncData" }; // Magic keyword used for mark encrypted QByteArray

    bool m_encryptionEnabled;

    mutable QRecursiveMutex m_mutex;

    // --- получение ключа шифрования из системного хранилища ---
    mutable KeyState m_keyState = KeyState::NotRequested;
    mutable QSet<QString> m_pendingWrites;      // шифруемые ключи, чьи значения ждут ключа в m_cache
    mutable bool m_encryptedReadMissed = false; // чтение вернуло пусто, потому что ключа ещё не было
    mutable bool m_keyWaitUsed = false;         // единственное ожидание хранилища за запуск уже было
    mutable QEventLoop *m_keyWaitLoop = nullptr;
    int m_keyFailures = 0;
    QTimer *m_keyRetryTimer = nullptr;
    SecureKeyLoader *m_keyLoader = nullptr;
    std::shared_ptr<SecureKeyLoaderLink> m_keyLink;
};

#endif // SECUREQSETTINGS_H
