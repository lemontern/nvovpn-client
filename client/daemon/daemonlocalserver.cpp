/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "daemonlocalserver.h"

#include <QDir>
#include <QFileInfo>
#include <QLocalSocket>

#include "daemonlocalserverconnection.h"
#include "leakdetector.h"
#include "logger.h"

// После остальных заголовков: на Windows ipcpeer.h и ipcpipeguard.h подключают windows.h.
#include "../../ipc/ipcpeer.h"
#include "../../ipc/ipcpipeguard.h"
#include "../../ipc/ipcsessionwatch.h"

#if defined(MZ_MACOS) || defined(MZ_LINUX)
#  include <sys/stat.h>
#  include <sys/types.h>
#  include <unistd.h>

constexpr const char* TMP_PATH = "/tmp/amneziavpn.socket";
constexpr const char* VAR_PATH = "/var/run/amneziavpn/daemon.socket";
#endif

namespace {
Logger logger("DaemonLocalServer");
}  // namespace

DaemonLocalServer::DaemonLocalServer(QObject* parent) : QObject(parent) {
  MZ_COUNT_CTOR(DaemonLocalServer);
}

DaemonLocalServer::~DaemonLocalServer() { MZ_COUNT_DTOR(DaemonLocalServer); }

bool DaemonLocalServer::initialize() {
  m_server.setSocketOptions(QLocalServer::WorldAccessOption);

  QString path = daemonPath();
  logger.debug() << "Server path:" << path;

#ifndef Q_OS_WIN
  // Убрать файл сокета, оставшийся от прежнего запуска. NvoVPN: только там, где канал — файл. На Windows это имя
  // именованного канала, а запрос «существует ли такой файл» подключается к каналу как клиент. Если имя заняла
  // чужая программа, служба (от имени системы) на каждой попытке подключалась бы к её каналу.
  if (QFileInfo::exists(path)) {
    QFile::remove(path);
  }
#endif

  // NvoVPN: первый экземпляр канала служба создаёт сама — он задаёт права канала (см. ipc/ipcpipeguard.h). По
  // этому каналу приложение передаёт настройки туннеля AmneziaWG вместе с ключами; посторонняя программа не
  // должна иметь возможности добавить к нему свои экземпляры. Свой экземпляр закрывается при выходе отсюда.
  amnezia::IpcPipeGuard guard;
  QString guardError;
  if (!guard.reserve(path, &guardError)) {
    logger.error() << "Failed to reserve the daemon path:" << guardError;
    return false;
  }

  if (!m_server.listen(path)) {
    logger.error() << "Failed to listen the daemon path:" << m_server.errorString();
    return false;
  }

  connect(&m_server, &QLocalServer::newConnection, [&] {
    logger.debug() << "New connection received";

    if (!m_server.hasPendingConnections()) {
      return;
    }

    QLocalSocket* socket = m_server.nextPendingConnection();
    Q_ASSERT(socket);
    if (!socket) {
      return;
    }

    // NvoVPN: командовать демоном туннеля может только наше приложение (см. ipc/ipcpeer.h).
    if (!amnezia::ipcPeerIsTrusted(socket)) {
      logger.warning() << "Connection rejected";
      socket->abort();
      socket->deleteLater();
      return;
    }
    amnezia::IpcSessionWatch::instance().clientConnected(socket, amnezia::ipcPeerProcessId(socket));

    DaemonLocalServerConnection* connection =
        new DaemonLocalServerConnection(&m_server, socket);
    connect(socket, &QLocalSocket::disconnected, connection,
            &DaemonLocalServerConnection::deleteLater);
  });

  return true;
}

QString DaemonLocalServer::daemonPath() const {
#if defined(MZ_WINDOWS)
  // NvoVPN: имя канала демона туннеля — своё. Прежнее совпадало с каналом оригинального AmneziaVPN: на компьютере
  // с обеими программами обе службы слушали одно имя, и команды окна (включить, выключить, состояние туннеля
  // AmneziaWG) могли уйти чужой службе. К этому имени подключается client/mozilla/localsocketcontroller.cpp.
  return "\\\\.\\pipe\\nvovpn";
#endif
#if defined(MZ_MACOS) || defined(MZ_LINUX)
  QDir dir("/var/run");
  if (!dir.exists()) {
    logger.warning() << "/var/run doesn't exist. Fallback /tmp.";
    return TMP_PATH;
  }

  if (dir.exists("amneziavpn")) {
    logger.debug() << "/var/run/amneziavpn seems to be usable";
    return VAR_PATH;
  }

  if (!dir.mkdir("amneziavpn")) {
    logger.warning() << "Failed to create /var/run/amneziavpn";
    return TMP_PATH;
  }

  if (chmod("/var/run/amneziavpn", S_IRWXU | S_IRWXG | S_IRWXO) < 0) {
    logger.warning()
        << "Failed to set the right permissions to /var/run/amneziavpn";
    return TMP_PATH;
  }

  return VAR_PATH;
#endif
}
