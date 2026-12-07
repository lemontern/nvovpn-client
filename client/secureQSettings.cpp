#include "secureQSettings.h"

#include "../client/3rd/QSimpleCrypto/src/include/QAead.h"
#include "../client/3rd/QSimpleCrypto/src/include/QBlockCipher.h"
#include "core/utils/utilities.h"
#include <QCoreApplication>
#include <QDataStream>
#include <QDebug>
#include <QEventLoop>
#include <QIODevice>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QSharedPointer>
#include <QThread>
#include <QTimer>

#include <atomic>
#include <functional>
#include <memory>
#include <utility>

#include <openssl/rand.h>

using namespace QKeychain;

// Где выполняются обращения к системному хранилищу ключей: 1 — в отдельном потоке, 0 — в потоке объекта.
// Windows и Android: обращение — синхронный вызов системы (CredReadW/CredWriteW, AndroidKeyStore через JNI),
// он может не возвращаться минутами, поэтому поток интерфейса им не занимаем. iOS/macOS: библиотека сама
// уводит работу в фоновую очередь и отвечает через главный поток, отдельный поток там не нужен.
#ifndef NVO_KEYCHAIN_WORKER_THREAD
#  if defined(Q_OS_WIN) || defined(Q_OS_ANDROID)
#    define NVO_KEYCHAIN_WORKER_THREAD 1
#  else
#    define NVO_KEYCHAIN_WORKER_THREAD 0
#  endif
#endif

namespace {
    constexpr const char *settingsKeyTag = "settingsKeyTag";
    constexpr const char *settingsIvTag = "settingsIvTag";
    constexpr const char *keyChainName = "AmneziaVPN-Keychain";

    // Сколько поток интерфейса согласен ждать системное хранилище ключей при чтении шифруемого значения.
    // Ожидание одно за запуск (сохранённый вход при старте); запись не ждёт вовсе.
    constexpr int keyWaitBudgetMs = 2500;
    // Пауза перед единственной повторной попыткой чтения после явной ошибки хранилища.
    constexpr int keyReadRetryMs = 500;
    // Паузы между новыми обращениями к хранилищу после отказа (последняя повторяется).
    constexpr int keyRetryDelaysMs[] = { 15000, 60000, 300000, 900000 };

    // Приложение закрывается: поток хранилища ключей, если он проснётся из долгого вызова системы уже после
    // этого, ничего не продолжает и к остальному приложению не обращается.
    std::atomic<bool> keychainShuttingDown { false };

    // Переключатель для проверки на стенде, см. SecureQSettings::keychainTestModeDescription().
    struct KeychainTestMode
    {
        int delayMs = 0;
        bool fail = false;
        bool active() const { return delayMs > 0 || fail; }
    };

    const KeychainTestMode &keychainTestMode()
    {
        static const KeychainTestMode mode = []() {
            KeychainTestMode parsed;
#if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS)
            const QStringList parts =
                    qEnvironmentVariable("NVOVPN_KEYCHAIN_TEST").split(QLatin1Char(','), Qt::SkipEmptyParts);
            for (const QString &rawPart : parts) {
                const QString part = rawPart.trimmed().toLower();
                if (part == QLatin1String("fail")) {
                    parsed.fail = true;
                } else if (part.startsWith(QLatin1String("delay="))) {
                    bool ok = false;
                    const int ms = part.mid(6).toInt(&ok);
                    if (ok) {
                        parsed.delayMs = qBound(0, ms, 600000);
                    }
                }
            }
#endif
            return parsed;
        }();
        return mode;
    }
}

#if NVO_KEYCHAIN_WORKER_THREAD
// Один поток на процесс для всех обращений к системному хранилищу ключей. Очередь заданий qtkeychain
// (JobExecutor) — общий на процесс объект без защиты от одновременного доступа: все задания должны
// создаваться и выполняться в одном и том же потоке, сколько бы объектов SecureQSettings ни было.
// Поток не удаляется: при выходе из приложения ему даётся 300 мс, а если он занят вызовом системы,
// он заканчивается вместе с процессом.
static QThread *keychainThread()
{
    static QThread *thread = []() {
        auto *created = new QThread;
        created->setObjectName(QStringLiteral("NvoKeychain"));
        created->start();
        if (qApp) {
            QObject::connect(qApp, &QCoreApplication::aboutToQuit, created, [created]() {
                keychainShuttingDown = true;
                created->quit();
                created->wait(300);
            });
        }
        return created;
    }();
    return thread;
}
#endif

// Связь загрузчика ключа (он может жить в другом потоке) с владельцем: владелец обнуляет указатель в деструкторе.
struct SecureKeyLoaderLink
{
    QMutex mutex;
    SecureQSettings *owner = nullptr;
};

// Получает ключ и вектор шифрования из системного хранилища ключей. Задания qtkeychain создаются и
// выполняются в потоке этого объекта. Заданий он не прерывает и не удаляет до их завершения:
//  * в qtkeychain 7460df6a на iOS/macOS удаление задания чтения до ответа системы кончается обращением по
//    нулевому указателю, когда ответ всё же приходит (keychain_apple.mm, keychainReadTaskFinished);
//  * незавершённое задание держит очередь библиотеки занятой: следующее не стартует, пока оно не завершится
//    или не будет удалено, так что обгонять его новым заданием бесполезно.
// Если хранилище молчит, ответа не будет вовсе: ждать ли и сколько — решает владелец.
class SecureKeyLoader : public QObject
{
public:
    struct Result
    {
        bool ok = false;
        QByteArray key;
        QByteArray iv;
        QStringList messages; // что пошло не так; в журнал это пишет владелец в своём потоке
    };
    using Done = std::function<void(const Result &)>;

    // Вызывать в потоке загрузчика; ответ приходит в нём же.
    void load(const Done &done)
    {
        m_messages.clear();
        obtain(QString::fromLatin1(settingsKeyTag), [this, done](const QByteArray &key) {
            if (key.isEmpty()) {
                finish(done, {}, {});
                return;
            }
            obtain(QString::fromLatin1(settingsIvTag), [this, done, key](const QByteArray &iv) { finish(done, key, iv); });
        });
    }

private:
    using ReadDone = std::function<void(QKeychain::Error error, const QByteArray &data, const QString &errorString)>;
    using WriteDone = std::function<void(QKeychain::Error error, const QString &errorString)>;
    using TagDone = std::function<void(const QByteArray &data)>; // пусто = получить не удалось

    void finish(const Done &done, const QByteArray &key, const QByteArray &iv)
    {
        Result result;
        if (!key.isEmpty() && !iv.isEmpty()) {
            result.ok = true;
            result.key = key;
            result.iv = iv;
        }
        result.messages = m_messages;
        m_messages.clear();
        done(result);
    }

    // Случайные байты для нового ключа шифрования, на весь размер (как CryptoUtils::generateRandomBytes в исходном
    // проекте). generatePrivateSalt() из QSimpleCrypto для этого не годится: она заполняет случайными только
    // 2 байта, остальные читает из стека за границей своего массива. Ошибка генератора — это ошибка создания
    // ключа (пустой результат), запасного варианта послабее нет.
    static QByteArray randomBytes(int size)
    {
        QByteArray buffer(size, Qt::Uninitialized);
        if (RAND_bytes(reinterpret_cast<unsigned char *>(buffer.data()), size) != 1) {
            return {};
        }
        return buffer;
    }

    void obtain(const QString &tag, const TagDone &done)
    {
        read(tag, [this, tag, done](QKeychain::Error error, const QByteArray &data, const QString &errorString) {
            if (error == QKeychain::NoError && !data.isEmpty()) {
                done(data);
                return;
            }
            if (error == QKeychain::EntryNotFound) {
                create(tag, done); // хранилище ответило: записи нет (первый запуск)
                return;
            }
            // Явная ошибка чтения либо «успех» с пустыми данными (так Android сообщает о сбое расшифровки).
            // Разовый сбой не должен стоить человеку сохранённого входа: одна повторная попытка, и только потом
            // новый ключ — так приложение само восстанавливается, когда ключ в хранилище системы утрачен.
            m_messages << QStringLiteral("keychain read of %1 failed (%2), one more attempt")
                                  .arg(tag, error == QKeychain::NoError ? QStringLiteral("empty data") : errorString);
            QTimer::singleShot(keyReadRetryMs, this, [this, tag, done]() {
                read(tag, [this, tag, done](QKeychain::Error error, const QByteArray &data, const QString &errorString) {
                    if (error == QKeychain::NoError && !data.isEmpty()) {
                        done(data);
                        return;
                    }
                    if (error != QKeychain::EntryNotFound) {
                        m_messages << QStringLiteral("keychain read of %1 failed again (%2), creating a new value")
                                              .arg(tag, error == QKeychain::NoError ? QStringLiteral("empty data") : errorString);
                    }
                    create(tag, done);
                });
            });
        });
    }

    void create(const QString &tag, const TagDone &done)
    {
        // длина прежняя — 32 байта и у ключа, и у вектора: уже сохранённое у людей читается как раньше
        const QByteArray fresh = randomBytes(32);
        if (fresh.isEmpty()) {
            m_messages << QStringLiteral("unable to generate a new value for %1: the random generator failed").arg(tag);
            done({});
            return;
        }

        write(tag, fresh, [this, tag, fresh, done](QKeychain::Error error, const QString &errorString) {
            if (error != QKeychain::NoError) {
                m_messages << QStringLiteral("keychain write of %1 failed (%2)").arg(tag, errorString);
                done({});
                return;
            }
            // check
            read(tag, [this, tag, fresh, done](QKeychain::Error, const QByteArray &stored, const QString &) {
                if (stored != fresh) {
                    m_messages << QStringLiteral("unable to store %1 in keychain (%2 bytes written, %3 read back)")
                                          .arg(tag).arg(fresh.size()).arg(stored.size());
                    done({});
                    return;
                }
                done(stored);
            });
        });
    }

    void read(const QString &tag, const ReadDone &done)
    {
        call([this, tag, done](bool fail) {
            if (fail) {
                done(QKeychain::OtherError, {}, QStringLiteral("NVOVPN_KEYCHAIN_TEST: fail"));
                return;
            }
            // без родителя: задание удаляет себя само после ответа системы
            auto *job = new ReadPasswordJob(QString::fromLatin1(keyChainName));
            job->setAutoDelete(true);
            job->setKey(tag);
            QObject::connect(job, &Job::finished, this, [job, done]() {
                if (!keychainShuttingDown) {
                    done(job->error(), job->binaryData(), job->errorString());
                }
            });
            job->start();
        });
    }

    void write(const QString &tag, const QByteArray &data, const WriteDone &done)
    {
        call([this, tag, data, done](bool fail) {
            if (fail) {
                done(QKeychain::OtherError, QStringLiteral("NVOVPN_KEYCHAIN_TEST: fail"));
                return;
            }
            auto *job = new WritePasswordJob(QString::fromLatin1(keyChainName));
            job->setAutoDelete(true);
            job->setKey(tag);
            job->setBinaryData(data);
            QObject::connect(job, &Job::finished, this, [job, done]() {
                if (!keychainShuttingDown) {
                    done(job->error(), job->errorString());
                }
            });
            job->start();
        });
    }

    // Одно обращение к хранилищу с учётом переключателя для стенда (без него — сразу).
    void call(const std::function<void(bool fail)> &start)
    {
        if (keychainShuttingDown) {
            return;
        }
        const KeychainTestMode &mode = keychainTestMode();
        if (!mode.active()) {
            start(false);
            return;
        }
        const bool fail = mode.fail;
        if (mode.delayMs > 0 && qApp && QThread::currentThread() != qApp->thread()) {
            QThread::msleep(mode.delayMs); // отдельный поток: как вызов системы, который долго не возвращается
            if (!keychainShuttingDown) {
                start(fail);
            }
            return;
        }
        QTimer::singleShot(mode.delayMs, this, [start, fail]() { start(fail); });
    }

    QStringList m_messages;
};

SecureQSettings::SecureQSettings(const QString &organization, const QString &application, QObject *parent, bool enableEncryption)
    : QObject { parent }, m_settings(organization, application, parent), encryptedKeys({ "Servers/serversList", "Conf/nvoToken" }), m_encryptionEnabled(enableEncryption)
{
    m_keyLink = std::make_shared<SecureKeyLoaderLink>();
    m_keyLink->owner = this;

    bool encrypted = m_settings.value("Conf/encrypted").toBool();

    // convert settings to encrypted for if updated to >= 2.1.0
    if (encryptionRequired() && !encrypted) {
        for (const QString &key : m_settings.allKeys()) {
            if (encryptedKeys.contains(key)) {
                // Уже зашифрованное значение переносить незачем (отметка Conf/encrypted пропадает после сброса
                // настроек, а значения при этом зашифрованы). И нельзя: при недоступном ключе чтение вернуло бы
                // пусто, а запись пустого стёрла бы сохранённое.
                const QVariant stored = m_settings.value(key);
                if (stored.userType() == QMetaType::QByteArray && stored.toByteArray().startsWith(magicString)) {
                    continue;
                }
                const QVariant &val = value(key);
                setValue(key, val);
            }
        }
        m_settings.setValue("Conf/encrypted", true);
    }
}

SecureQSettings::~SecureQSettings()
{
    {
        QMutexLocker linkLocker(&m_keyLink->mutex);
        m_keyLink->owner = nullptr;
    }

#if NVO_KEYCHAIN_WORKER_THREAD
    // Загрузчик живёт в общем потоке хранилища ключей и удаляется там же, когда поток освободится
    // (если он сейчас занят вызовом системы — после возврата из вызова). Ждать его незачем.
    if (m_keyLoader) {
        m_keyLoader->deleteLater();
    }
#endif
}

QVariant SecureQSettings::value(const QString &key, const QVariant &defaultValue) const
{
    QMutexLocker locker(&m_mutex);

    if (m_cache.contains(key)) {
        return m_cache.value(key);
    }

    if (!m_settings.contains(key))
        return defaultValue;

    QVariant retVal;

    // check if value is not encrypted, v. < 2.0.x
    retVal = m_settings.value(key);
    if (retVal.isValid()) {
        if (retVal.userType() == QMetaType::QByteArray && retVal.toByteArray().mid(0, magicString.size()) == magicString) {

            if (!ensureEncKey(true)) {
                // Ключа нет: системное хранилище ещё не ответило или отказало. Результат не кэшируем —
                // когда ключ придёт, значение прочитается; о приходе ключа сообщит encryptionKeyArrived
                // (на него подписан вход; список серверов до следующей записи остаётся пустым).
                qCritical() << "SecureQSettings::value Decryption requested, but the key is not available";
                m_encryptedReadMissed = true;
                noteKeyWanted();
                return {};
            }

            QByteArray encryptedValue = retVal.toByteArray().mid(magicString.size());

            QByteArray decryptedValue = decryptText(encryptedValue);
            QDataStream ds(&decryptedValue, QIODevice::ReadOnly);

            ds >> retVal;

            if (!retVal.isValid()) {
                qWarning() << "SecureQSettings::value settings decryption failed";
                retVal = QVariant();
            }
        }
    } else {
        qWarning() << "SecureQSettings::value invalid QVariant value";
        retVal = QVariant();
    }

    m_cache.insert(key, retVal);
    return retVal;
}

void SecureQSettings::setValue(const QString &key, const QVariant &value)
{
    QMutexLocker locker(&m_mutex);

    if (encryptionRequired() && encryptedKeys.contains(key)) {
        if (ensureEncKey(false)) {
            writeEncrypted(key, value);
            m_pendingWrites.remove(key);
        } else {
            // Ключа шифрования пока нет. Хранилище не ждём и открытым текстом не пишем: значение остаётся
            // в памяти и запишется само, когда хранилище ответит (flushPendingWrites).
            // Прежнее сохранённое значение, если оно другое, убираем сразу: после перезапуска приложение
            // не должно поднять устаревшее (например, вход под прежним аккаунтом).
            const bool sameAsStored = !m_pendingWrites.contains(key) && m_cache.contains(key)
                    && m_cache.value(key) == value && m_settings.contains(key);
            if (!sameAsStored) {
                m_settings.remove(key);
            }
            m_pendingWrites.insert(key);
            noteKeyWanted();
        }

    } else {
        m_settings.setValue(key, value);
    }

    m_cache.insert(key, value);
}

void SecureQSettings::remove(const QString &key)
{
    QMutexLocker locker(&m_mutex);

    m_settings.remove(key);
    m_cache.remove(key);
    m_pendingWrites.remove(key);
}

bool SecureQSettings::isWritePending(const QString &key) const
{
    QMutexLocker locker(&m_mutex);

    return m_pendingWrites.contains(key);
}

QByteArray SecureQSettings::backupAppConfig() const
{
    QMutexLocker locker(&m_mutex);

    QJsonObject cfg;

    const auto needToBackup = [this](const auto &key) {
      for (const auto &item : m_fieldsToBackup)
      {
        if (key == "Conf/installationUuid")
        {
          return false;
        }

        if (key.startsWith(item))
        {
            return true;
        }
      }

      return false;
    };

    for (const QString &key : m_settings.allKeys()) {

        if (!needToBackup(key))
        {
            continue;
        }

        cfg.insert(key, QJsonValue::fromVariant(value(key)));
    }

    return QJsonDocument(cfg).toJson();
}

bool SecureQSettings::restoreAppConfig(const QByteArray &json)
{
    QMutexLocker locker(&m_mutex);

    QJsonObject cfg = QJsonDocument::fromJson(json).object();
    if (cfg.isEmpty())
        return false;

    for (const QString &key : cfg.keys()) {
        if (key == "Conf/installationUuid") {
            continue;
        }

        setValue(key, cfg.value(key).toVariant());
    }

    return true;
}

void SecureQSettings::clearSettings()
{
    QMutexLocker locker(&m_mutex);
    m_settings.clear();
    m_cache.clear();
    m_pendingWrites.clear();
}

QByteArray SecureQSettings::encryptText(const QByteArray &value) const
{
    QSimpleCrypto::QBlockCipher cipher;
    QByteArray result;
    try {
        result = cipher.encryptAesBlockCipher(value, m_key, m_iv);
    } catch (...) { // todo change error handling in QSimpleCrypto?
        qCritical() << "error when encrypting the settings value";
    }
    return result;
}

QByteArray SecureQSettings::decryptText(const QByteArray &ba) const
{
    QSimpleCrypto::QBlockCipher cipher;
    QByteArray result;
    try {
        result = cipher.decryptAesBlockCipher(ba, m_key, m_iv);
    } catch (...) { // todo change error handling in QSimpleCrypto?
        qCritical() << "error when decrypting the settings value";
    }
    return result;
}

bool SecureQSettings::encryptionRequired() const
{
    if (!m_encryptionEnabled) {
        return false;
    }
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    // QtKeyChain failing on Linux
    return false;
#endif
    return true;
}

bool SecureQSettings::ensureEncKey(bool mayWait) const
{
    if (m_keyState == KeyState::Ready) {
        return true;
    }
    if (m_keyState == KeyState::NotRequested) {
        beginKeyLoad();
    }
    // После отказа хранилища новые обращения идут по таймеру (armKeyRetryTimer), а не из каждого чтения и записи.
    if (m_keyState != KeyState::Loading || !mayWait || m_keyWaitUsed || m_keyWaitLoop
        || QThread::currentThread() != thread()) {
        return false;
    }

    // Единственное ожидание за запуск: сохранённый вход при старте. Цикл событий при этом работает.
    m_keyWaitUsed = true;
    QEventLoop loop;
    m_keyWaitLoop = &loop;
    QTimer::singleShot(keyWaitBudgetMs, &loop, &QEventLoop::quit);
    loop.exec();
    m_keyWaitLoop = nullptr;

    if (m_keyState == KeyState::Loading) {
        qWarning() << "SecureQSettings: the system key storage has not answered in" << keyWaitBudgetMs
                   << "ms, going on without the saved values";
    }
    return m_keyState == KeyState::Ready;
}

void SecureQSettings::beginKeyLoad() const
{
    m_keyState = KeyState::Loading;

    // Загрузчик и его поток создаются в потоке этого объекта.
    auto *self = const_cast<SecureQSettings *>(this);
    if (QThread::currentThread() == thread()) {
        self->startKeyLoad();
    } else {
        QMetaObject::invokeMethod(self, [self]() { self->startKeyLoad(); }, Qt::QueuedConnection);
    }
}

void SecureQSettings::startKeyLoad()
{
    if (!m_keyLoader) {
        m_keyLoader = new SecureKeyLoader;
#if NVO_KEYCHAIN_WORKER_THREAD
        m_keyLoader->moveToThread(keychainThread());
#else
        m_keyLoader->setParent(this);
#endif
    }

    SecureKeyLoader *loader = m_keyLoader;
    const std::shared_ptr<SecureKeyLoaderLink> link = m_keyLink;
    QMetaObject::invokeMethod(loader, [loader, link]() {
        loader->load([link](const SecureKeyLoader::Result &result) {
            // поток загрузчика; владельца к этому моменту может уже не быть
            QMutexLocker linkLocker(&link->mutex);
            SecureQSettings *owner = link->owner;
            if (!owner) {
                return;
            }
            QMetaObject::invokeMethod(owner, [owner, result]() {
                owner->applyLoadedKey(result.ok, result.key, result.iv, result.messages);
            }, Qt::QueuedConnection);
        });
    }, Qt::QueuedConnection);
}

void SecureQSettings::applyLoadedKey(bool ok, const QByteArray &key, const QByteArray &iv, const QStringList &messages)
{
    for (const QString &message : messages) {
        qCritical().noquote() << "SecureQSettings:" << message;
    }

    bool arrivedAfterMiss = false;
    {
        QMutexLocker locker(&m_mutex);

        if (m_keyState != KeyState::Loading) {
            return;
        }

        if (ok && !key.isEmpty() && !iv.isEmpty()) {
            m_key = key;
            m_iv = iv;
            m_keyState = KeyState::Ready;
            m_keyFailures = 0;
            arrivedAfterMiss = keyWanted();
            m_encryptedReadMissed = false;
            flushPendingWrites();
            if (arrivedAfterMiss) {
                qInfo() << "SecureQSettings: the system key storage has answered, deferred values are stored";
            }
        } else {
            m_keyState = KeyState::Failed;
            ++m_keyFailures;
            qCritical() << "SecureQSettings: the system key storage is not available, encrypted values are kept in memory only";
            if (keyWanted()) {
                armKeyRetryTimer(false);
            }
        }

        if (m_keyWaitLoop) {
            m_keyWaitLoop->quit();
        }
    }

    if (arrivedAfterMiss) {
        emit encryptionKeyArrived();
    }
}

void SecureQSettings::noteKeyWanted() const
{
    // Пока идёт обращение к хранилищу, ответ ещё придёт сам; повтор нужен только после отказа.
    if (m_keyState != KeyState::Failed) {
        return;
    }
    auto *self = const_cast<SecureQSettings *>(this);
    QMetaObject::invokeMethod(self, [self]() { self->armKeyRetryTimer(true); }, Qt::QueuedConnection);
}

void SecureQSettings::armKeyRetryTimer(bool soon)
{
    QMutexLocker locker(&m_mutex);

    if (m_keyState != KeyState::Failed) {
        return;
    }

    if (!m_keyRetryTimer) {
        m_keyRetryTimer = new QTimer(this);
        m_keyRetryTimer->setSingleShot(true);
        connect(m_keyRetryTimer, &QTimer::timeout, this, [this]() {
            QMutexLocker locker(&m_mutex);
            if (m_keyState == KeyState::Failed && keyWanted()) {
                beginKeyLoad();
            }
        });
    }

    // soon — появилось новое значение, которому нужен ключ: следующее обращение не позже первой паузы.
    const int steps = int(sizeof(keyRetryDelaysMs) / sizeof(keyRetryDelaysMs[0]));
    const int delay = soon ? keyRetryDelaysMs[0] : keyRetryDelaysMs[qBound(0, m_keyFailures - 1, steps - 1)];
    if (m_keyRetryTimer->isActive() && m_keyRetryTimer->remainingTime() <= delay) {
        return;
    }
    m_keyRetryTimer->start(delay);
}

bool SecureQSettings::keyWanted() const
{
    return m_encryptedReadMissed || !m_pendingWrites.isEmpty();
}

void SecureQSettings::writeEncrypted(const QString &key, const QVariant &value)
{
    QByteArray decryptedValue;
    {
        QDataStream ds(&decryptedValue, QIODevice::WriteOnly);
        ds << value;
    }

    QByteArray encryptedValue = encryptText(decryptedValue);
    m_settings.setValue(key, magicString + encryptedValue);
}

void SecureQSettings::flushPendingWrites()
{
    for (const QString &key : std::as_const(m_pendingWrites)) {
        if (m_cache.contains(key)) {
            writeEncrypted(key, m_cache.value(key));
        }
    }
    m_pendingWrites.clear();
}

QString SecureQSettings::keychainTestModeDescription()
{
    const KeychainTestMode &mode = keychainTestMode();
    if (!mode.active()) {
        return {};
    }

    QStringList parts;
    if (mode.delayMs > 0) {
        parts << QStringLiteral("every call is delayed by %1 ms").arg(mode.delayMs);
    }
    if (mode.fail) {
        parts << QStringLiteral("every call fails, nothing is stored");
    }
    return parts.join(QStringLiteral("; "));
}

void SecureQSettings::announceKeychainTestMode()
{
    const QString description = keychainTestModeDescription();
    if (!description.isEmpty()) {
        qWarning().noquote() << "TEST MODE of the system key storage is ON (environment variable NVOVPN_KEYCHAIN_TEST):"
                             << description;
    }
}
