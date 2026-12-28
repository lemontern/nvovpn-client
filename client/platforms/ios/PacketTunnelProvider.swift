import Foundation
import NetworkExtension
import Network
import os
import Darwin
// NvoVPN: OpenVPN есть только на macOS NE; на iOS адаптер не линкуется (AmneziaWG-only, App Store 4.3).
#if canImport(OpenVPNAdapter)
import OpenVPNAdapter
#endif

// NvoVPN: индекс активного физического интерфейса живёт В ПРОЦЕССЕ, а не в объекте провайдера.
//
// Указатель на sock-колбэк отдаётся Go-рантайму xray, и тот зовёт колбэк из СВОИХ потоков на
// каждый исходящий сокет — в том числе после остановки туннеля и после освобождения провайдера
// (в одном системном расширении macOS последовательно живут несколько сессий: awg → VLESS →
// смена страны). Раньше в колбэк отдавался Unmanaged.passUnretained(self), поэтому обращение к
// уже освобождённому провайдеру роняло расширение целиком:
//   EXC_BAD_ACCESS (SIGQUIT), KERN_INVALID_ADDRESS at 0x20
//   closure #1 in PacketTunnelProvider.setupAndStartXray ← amnezia_xray_invokesockcallback
// (крэш AmneziaVPNNetworkExtension 01.09.2026, туннель умирал через несколько минут работы).
//
// Колбэк больше НЕ разыменовывает объекты — только читает это значение, поэтому пережить
// провайдера он не может. Заодно снимается гонка: индекс пишется на pathMonitorQueue,
// а читается из потока xray.
private let nvoIfaceIdxLock: UnsafeMutablePointer<os_unfair_lock_s> = {
    let lock = UnsafeMutablePointer<os_unfair_lock_s>.allocate(capacity: 1)
    lock.initialize(to: os_unfair_lock_s())
    return lock
}()

private let nvoIfaceIdxBox: UnsafeMutablePointer<UInt32> = {
    let box = UnsafeMutablePointer<UInt32>.allocate(capacity: 1)
    box.initialize(to: 0)
    return box
}()

func nvoSetActiveIfaceIdx(_ value: UInt32) {
    os_unfair_lock_lock(nvoIfaceIdxLock)
    nvoIfaceIdxBox.pointee = value
    os_unfair_lock_unlock(nvoIfaceIdxLock)
}

func nvoActiveIfaceIdx() -> UInt32 {
    os_unfair_lock_lock(nvoIfaceIdxLock)
    let value = nvoIfaceIdxBox.pointee
    os_unfair_lock_unlock(nvoIfaceIdxLock)
    return value
}

// Привязка исходящего сокета xray к активному физическому интерфейсу (защита от петли
// маршрутизации). Свободная функция без захвата контекста — вызывается из потоков Go.
func nvoBindSocketToActiveInterface(_ fd: uintptr_t) {
    var idx = nvoActiveIfaceIdx()
    guard idx != 0 else { return }

    withUnsafePointer(to: &idx) { ptr in
        setsockopt(Int32(fd), IPPROTO_IP, IP_BOUND_IF, ptr, socklen_t(MemoryLayout<UInt32>.size))
        setsockopt(Int32(fd), IPPROTO_IPV6, IPV6_BOUND_IF, ptr, socklen_t(MemoryLayout<UInt32>.size))
    }
}

/// Счётчики трафика сетевого интерфейса (rx/tx) по его имени.
/// Нужны для статуса stealth-туннеля: у hev-socks5-tunnel своей статистики нет.
func nvoInterfaceCounters(_ name: String) -> (rx: UInt64, tx: UInt64)? {
    var head: UnsafeMutablePointer<ifaddrs>?
    guard getifaddrs(&head) == 0, let first = head else { return nil }
    defer { freeifaddrs(head) }

    var cursor: UnsafeMutablePointer<ifaddrs>? = first
    while let entry = cursor {
        defer { cursor = entry.pointee.ifa_next }
        guard let rawName = entry.pointee.ifa_name,
              String(cString: rawName) == name,
              entry.pointee.ifa_addr?.pointee.sa_family == UInt8(AF_LINK),
              let raw = entry.pointee.ifa_data else { continue }
        let data = raw.assumingMemoryBound(to: if_data.self).pointee
        return (UInt64(data.ifi_ibytes), UInt64(data.ifi_obytes))
    }
    return nil
}

/// Контекст для C-колбэка: указатель живёт всё время работы процесса, колбэк его не читает.
func nvoIfaceIdxContext() -> UnsafeMutableRawPointer {
    UnsafeMutableRawPointer(nvoIfaceIdxBox)
}

enum TunnelProtoType: String {
  case wireguard, openvpn, xray

}

struct Constants {
  static let kDefaultPathKey = "defaultPath"
  static let processQueueName = "com.nvovpn.app.process-packets"
  static let kActivationAttemptId = "activationAttemptId"
  static let ovpnConfigKey = "ovpn"
  static let xrayConfigKey = "xray"
  static let wireGuardConfigKey = "wireguard"
  static let loggerTag = "NET"
  
  static let kActionStart = "start"
  static let kActionRestart = "restart"
  static let kActionStop = "stop"
  static let kActionGetTunnelId = "getTunnelId"
  static let kActionStatus = "status"
  static let kActionIsServerReachable = "isServerReachable"
  static let kMessageKeyAction = "action"
  static let kMessageKeyTunnelId = "tunnelId"
  static let kMessageKeyConfig = "config"
  static let kMessageKeyErrorCode = "errorCode"
  static let kMessageKeyHost = "host"
  static let kMessageKeyPort = "port"
  static let kMessageKeyOnDemand = "is-on-demand"
  static let kMessageKeySplitTunnelType = "SplitTunnelType"
  static let kMessageKeySplitTunnelSites = "SplitTunnelSites"
}

class PacketTunnelProvider: NEPacketTunnelProvider {
    var wgAdapter: WireGuardAdapter?
#if canImport(OpenVPNAdapter)
    var ovpnAdapter: OpenVPNAdapter?
    private lazy var openVPNPacketFlowAdapter = PacketTunnelFlowAdapter(flow: packetFlow)
#endif
    private let pathMonitorQueue = DispatchQueue(label: Constants.processQueueName + ".path-monitor")
    private let networkChangeQueue = DispatchQueue(label: Constants.processQueueName + ".network-change")
    private let pathMonitor = NWPathMonitor()
    private var didReceiveInitialPathUpdate = false
    private var currentPath: Network.NWPath?
    private var currentPathSignature: String?
    private var pendingOpenVPNReconnectWorkItem: DispatchWorkItem?
    private var pendingNetworkChangeWorkItem: DispatchWorkItem?
    private var isApplyingNetworkChange = false
    // 07.10.2026: полный конфиг xray последнего запуска (с локальным SOCKS-портом и учёткой для hev) — чтобы при
    // смене сети перезапускать ТОЛЬКО ядро xray на тех же порту и учётке, не трогая hev-socks5-tunnel.
    var lastXrayConfigData: Data?
    // 28.12.2026: кто останавливает stealth-туннель и завершает процесс — stopTunnel или страховка после неудачного
    // перезапуска ядра (см. NvoXrayShutdown и restartXrayCoreForNetworkChange).
    let xrayShutdown = NvoXrayShutdown()
#if canImport(OpenVPNAdapter)
    private var lastOpenVPNReachabilityStatus: OpenVPNReachabilityStatus?
#endif

    var splitTunnelType: Int?
    var splitTunnelSites: [String]?
#if canImport(OpenVPNAdapter)
    var openVpnDnsServers: [String] = []
    var openVpnRemoteAddress: String?
    var openVpnRedirectGatewayDef1 = false
    var openVpnLocalAddress: String?
    var openVpnLocalMask: String?
    var openVpnGatewayAddress: String?
    var lastOpenVPNSettings: NEPacketTunnelNetworkSettings?
    var lastOpenVPNStatsLogTime = Date.distantPast

    let vpnReachability = OpenVPNReachability()
#endif

    var startHandler: ((Error?) -> Void)?
    var stopHandler: (() -> Void)?
    var protoType: TunnelProtoType?

    // Хранится в процессе, а не в объекте: значение читает sock-колбэк xray из потоков Go,
    // который переживает провайдера (см. nvoActiveIfaceIdx в PacketTunnelProvider+Xray.swift).
    var activeIfaceIdx: UInt32 {
        get { nvoActiveIfaceIdx() }
        set { nvoSetActiveIfaceIdx(newValue) }
    }

#if canImport(OpenVPNAdapter)
    func openVPNPacketFlow() -> OpenVPNAdapterPacketFlow {
        openVPNPacketFlowAdapter
    }
#endif

    override init() {
        super.init()
        pathMonitor.pathUpdateHandler = { [weak self] path in
            guard let self else { return }
            self.currentPath = path
            let signature = self.pathSignature(for: path)
            let hasMeaningfulChange = self.currentPathSignature != signature
            self.currentPathSignature = signature
            self.updateActiveInterfaceIndex(for: path)

            guard self.didReceiveInitialPathUpdate else {
                self.didReceiveInitialPathUpdate = true
                return
            }

            guard hasMeaningfulChange, let proto = self.protoType else { return }

            // WireGuard/AWG and OpenVPN manages network changes internally in its own adapter.
            if proto == .wireguard || proto == .openvpn {
                return
            }

#if canImport(OpenVPNAdapter)
            if proto == .openvpn {
                self.scheduleOpenVPNReconnect(reason: "NWPath changed")
                return
            }
#endif

            if self.isApplyingNetworkChange || self.reasserting {
                xrayLog(.debug, message: "Ignoring path change while xray restart is in progress")
                return
            }

            self.scheduleNetworkChangeHandling(for: proto, path: path)
        }
        pathMonitor.start(queue: pathMonitorQueue)

        currentPath = pathMonitor.currentPath
        currentPathSignature = pathSignature(for: pathMonitor.currentPath)
    }

    func updateActiveInterfaceIndex(for path: Network.NWPath?) {
        guard let path else {
            activeIfaceIdx = 0
            return
        }

        let preferredTypes: [NWInterface.InterfaceType] = [.wiredEthernet, .wifi, .cellular, .other]

        let nonLoopbackInterfaces = path.availableInterfaces.filter { $0.type != .loopback }
        let activeInterfaces = nonLoopbackInterfaces.filter { path.usesInterfaceType($0.type) }

        var candidate = preferredTypes.compactMap { type in
            activeInterfaces.first { $0.type == type }
        }.first ?? activeInterfaces.first ?? nonLoopbackInterfaces.first

#if os(iOS)
        // 17.09.2026: на iOS привязываем сокеты xray ТОЛЬКО к физическому интерфейсу. Если в пути
        // остались лишь виртуальные (utun нашего же туннеля, ipsec), привязка уводила исходящие
        // соединения xray в собственный туннель — до сервера не уходило ничего. Факты: VLESS на
        // мобильном интернете не заработал ни у одного из 4 пользователей 1.0.2 (на входе ноль
        // авторизованных соединений), на домашнем Wi-Fi работает у всех трёх. Без привязки
        // расширение идёт по физическому маршруту — так в этом же процессе работает AmneziaWG.
        if let c = candidate, ![.wifi, .cellular, .wiredEthernet].contains(c.type) {
            candidate = nil
        }
#endif

        let newIdx = candidate.map { UInt32($0.index) } ?? 0
        if newIdx != activeIfaceIdx {
            // 17.09.2026: к какому интерфейсу привязываются исходящие сокеты xray — для разбора
            // «на Wi-Fi VLESS работает, на сотовой нет» по журналу телефона.
            let all = nonLoopbackInterfaces.map { "\($0.name)#\($0.index)/\($0.type)" }.joined(separator: ",")
            xrayLog(.default, message: "bind iface: \(candidate?.name ?? "-")#\(newIdx) status=\(path.status) path=[\(all)]")
        }
        activeIfaceIdx = newIdx
    }

    func updateActiveInterfaceIndexForCurrentPath() {
        if let currentPath {
            currentPathSignature = pathSignature(for: currentPath)
            updateActiveInterfaceIndex(for: currentPath)
            return
        }

        currentPath = pathMonitor.currentPath
        currentPathSignature = pathSignature(for: pathMonitor.currentPath)
        updateActiveInterfaceIndex(for: pathMonitor.currentPath)
    }

  override func handleAppMessage(_ messageData: Data, completionHandler: ((Data?) -> Void)? = nil) {
      if messageData.count == 1 && messageData[0] == 0 {
          guard let completionHandler else { return }
          if protoType == .wireguard {
              handleWireguardAppMessage(messageData, completionHandler: completionHandler)
          } else {
              completionHandler(nil)
          }
          return
      }

      guard let message = String(data: messageData, encoding: .utf8) else {
          if let completionHandler {
              completionHandler(nil)
          }
          return
      }

      neLog(.info, title: "App said: ", message: message)

      guard let message = try? JSONSerialization.jsonObject(with: messageData, options: []) as? [String: Any] else {
          if protoType == .wireguard {
              handleWireguardAppMessage(messageData, completionHandler: completionHandler)
              return
          }
          neLog(.error, message: "Failed to serialize message from app")
          return
      }

      guard let completionHandler else {
          neLog(.error, message: "Missing message completion handler")
          return
      }

      guard let action = message[Constants.kMessageKeyAction] as? String else {
          neLog(.error, message: "Missing action key in app message")
          completionHandler(nil)
          return
      }

      if action == Constants.kActionStatus {
          handleStatusAppMessage(messageData,
                                 completionHandler: completionHandler)
      }
  }

    override func startTunnel(options: [String : NSObject]? = nil,
                              completionHandler: @escaping ((any Error)?) -> Void) {
        let activationAttemptId = options?[Constants.kActivationAttemptId] as? String
        let errorNotifier = ErrorNotifier(activationAttemptId: activationAttemptId)

        neLog(.info, message: "Start tunnel")
        if let vpnProto = protocolConfiguration as? NEVPNProtocol {
            if #available(iOS 14.0, macOS 11.0, *) {
                var details = "includeAllNetworks=\(vpnProto.includeAllNetworks)"
                if #available(iOS 14.2, macOS 11.0, *) {
                    details += " excludeLocalNetworks=\(vpnProto.excludeLocalNetworks)"
                }
                neLog(.info, title: "Protocol", message: details)
            }
        }

        if let protocolConfiguration = protocolConfiguration as? NETunnelProviderProtocol {
            let providerConfiguration = protocolConfiguration.providerConfiguration
            let providerKeys = providerConfiguration?.keys.sorted().joined(separator: ",") ?? ""
            var protocolDetails = "bundleId=\(protocolConfiguration.providerBundleIdentifier ?? "") keys=[\(providerKeys)]"
            if let ovpnData = providerConfiguration?[Constants.ovpnConfigKey] as? Data {
                let preview = String(decoding: ovpnData.prefix(512), as: UTF8.self)
                protocolDetails += " ovpnBytes=\(ovpnData.count) ovpnPreview=\(preview)"
            }
            neLog(.info, title: "Protocol", message: protocolDetails)

            if (providerConfiguration?[Constants.ovpnConfigKey] as? Data) != nil {
                protoType = .openvpn
            } else if (providerConfiguration?[Constants.wireGuardConfigKey] as? Data) != nil {
                protoType = .wireguard
            } else if (providerConfiguration?[Constants.xrayConfigKey] as? Data) != nil {
                protoType = .xray
            }
        }

        guard let protoType else {
            let error = NSError(domain: "Protocol is not selected", code: 0)
            completionHandler(error)
            return
        }

        cancelPendingOpenVPNReconnect()
        cancelPendingNetworkChangeHandling()
        didReceiveInitialPathUpdate = false
        updateActiveInterfaceIndexForCurrentPath()

        switch protoType {
        case .wireguard:
            startWireguard(activationAttemptId: activationAttemptId,
                           errorNotifier: errorNotifier,
                           completionHandler: completionHandler)
        case .openvpn:
            startOpenVPN(completionHandler: completionHandler)
        case .xray:
            startXray(completionHandler: completionHandler)

        }
    }

  
    override func stopTunnel(with reason: NEProviderStopReason, completionHandler: @escaping () -> Void) {
        cancelPendingOpenVPNReconnect()
        cancelPendingNetworkChangeHandling()

        // 07.10.2026: сторож остановки. На Mac (macOS 27) остановка stealth-туннеля повисла: после
        // «Calling stopTunnelWithReason» не вызвались ни completionHandler, ни exit(0), процесс расширения
        // остался «останавливающимся», и ВСЕ следующие подключения висели «Подключаем…» до перезагрузки
        // (система шлёт start в зависший процесс, тот молчит). Если протокол не остановился за 5 с —
        // сообщаем системе, что остановились, и завершаем процесс сразу (_exit, без atexit: зависший поток
        // мог держать их блокировки). Следующее подключение система поднимет в свежем расширении.
        let finish = NvoStopOnce(completionHandler)
        DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + 5) {
            if finish.fire() {
                neLog(.error, message: "stopTunnel: protocol did not stop in 5 s, forcing extension exit")
                DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + 0.3) {
                    _exit(0)
                }
            }
        }

        guard let protoType else {
            finish.fire()
            return
        }

        switch protoType {
        case .wireguard:
            stopWireguard(with: reason,
                          completionHandler: { finish.fire() })
        case .openvpn:
            stopOpenVPN(with: reason,
                        completionHandler: { finish.fire() })
        case .xray:
            // 28.12.2026: остановку stealth-туннеля и завершение процесса выполняет тот, кто занял их первым.
            // Если ядро не поднялось после смены сети и система за секунду не вошла сюда, это уже делает страховка
            // (см. restartXrayCoreForNetworkChange): тогда системе только отвечаем — второй остановки и второго
            // exit не будет.
            guard xrayShutdown.claimForStop() else {
                finish.fire()
                return
            }
            // Останавливаем не на очереди провайдера: если ядро xray или hev-socks5-tunnel зависнут,
            // сторож выше всё равно сработает.
            DispatchQueue.global(qos: .userInitiated).async {
              self.stopXray {
                finish.fire()
                // hev-socks5-tunnel не переживает повторную инициализацию в ОДНОМ процессе:
                // после quit() состояние lwIP не сбрасывается, и второй Socks5Tunnel.run()
                // падает в netif_add по abort() — расширение умирает целиком.
                //   EXC_CRASH (SIGABRT): netif_add ← hev_socks5_tunnel_init ← Socks5Tunnel.run
                //   ← setupAndRunTun2socks   (крэш 02.09.2026 при повторном подключении)
                // Поэтому после остановки stealth-туннеля завершаем процесс: следующее
                // подключение система поднимет в свежем расширении, где lwIP чист.
                // Система этого и ждёт — иначе в журнале «Extension exit timer expired …
                // notify that extension failed».
                // 07.10.2026: не на main — если главная очередь занята, exit не наступал бы вовсе.
                DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + 0.2) {
                    exit(0)
                }
              }
            }
        }
    }
  
    func handleStatusAppMessage(_ messageData: Data, completionHandler: ((Data?) -> Void)? = nil) {
        guard let protoType else {
            completionHandler?(nil)
            return
        }

        switch protoType {
        case .wireguard:
            handleWireguardStatusMessage(messageData, completionHandler: completionHandler)
        case .openvpn:
            handleOpenVPNStatusMessage(messageData, completionHandler: completionHandler)
        case .xray:
            // Раньше здесь стоял break БЕЗ вызова completionHandler: расширение просто не отвечало
            // на запрос статуса, и приложение считало его «молчащим» (см. IosController::checkStatus).
            handleXrayStatusMessage(messageData, completionHandler: completionHandler)
        }
    }
  
    // MARK: Network observing methods
    override func observeValue(forKeyPath keyPath: String?,
                               of object: Any?,
                               change: [NSKeyValueChangeKey: Any]?,
                               context: UnsafeMutableRawPointer?) {
        guard Constants.kDefaultPathKey == keyPath else {
            return
        }
    }
  
    private func handle(networkChange changePath: Network.NWPath, completion: @escaping (Error?) -> Void) {
        guard protoType == .xray else {
            updateActiveInterfaceIndex(for: changePath)
            completion(nil)
            return
        }

        updateActiveInterfaceIndex(for: changePath)
        reasserting = true
        // 07.10.2026: перезапускаем только ядро xray. Прежний путь stopXray{} + startXray{} заново звал
        // Socks5Tunnel.run в ТОМ ЖЕ процессе, а lwIP hev-socks5-tunnel повторной инициализации не переживает:
        // SIGABRT в tcp_input/ip6_input (Mac владельца 07.10, через 0,7 с после подключения, «Plugin failed» →
        // обрыв и переподключение ~17 с) или в netif_add (02.09). hev держит utun и ходит в локальный SOCKS xray
        // на том же порту — его трогать не нужно; оборвутся только текущие соединения, новые пойдут сразу.
        xrayLog(.info, message: "Applying network change: restarting xray core only (hev keeps running)")
        restartXrayCoreForNetworkChange { [weak self] error in
            self?.reasserting = false
            completion(error)
        }
    }

    private func scheduleNetworkChangeHandling(for proto: TunnelProtoType, path: Network.NWPath) {
        guard proto == .xray else { return }

        pendingNetworkChangeWorkItem?.cancel()

        let workItem = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.pendingNetworkChangeWorkItem = nil

            if self.isApplyingNetworkChange || self.reasserting {
                xrayLog(.debug, message: "Skipping network change while restart is already in progress")
                return
            }

            self.isApplyingNetworkChange = true
            DispatchQueue.main.async { [self] in
                self.handle(networkChange: path) { [weak self] error in
                    if let error, let self, self.protoType == .xray {
                        self.cancelTunnelWithError(error)
                    }
                    self?.networkChangeQueue.async {
                        self?.isApplyingNetworkChange = false
                    }
                }
            }
        }

        pendingNetworkChangeWorkItem = workItem
        networkChangeQueue.asyncAfter(deadline: .now() + 1.0, execute: workItem)
    }

#if canImport(OpenVPNAdapter)
    private func scheduleOpenVPNReconnect(reason: String) {
        guard protoType == .openvpn else { return }

        pendingOpenVPNReconnectWorkItem?.cancel()

        let workItem = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.pendingOpenVPNReconnectWorkItem = nil

            guard self.protoType == .openvpn else { return }

            if self.reasserting {
                ovpnLog(.debug, message: "Skipping OpenVPN reconnect while session is already reasserting")
                return
            }

            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                guard !self.reasserting else {
                    ovpnLog(.debug, message: "Skipping OpenVPN reconnect while session is already reasserting")
                    return
                }

                ovpnLog(.info, message: "\(reason), reconnecting OpenVPN session")
                self.ovpnAdapter?.reconnect(afterTimeInterval: 1)
            }
        }

        pendingOpenVPNReconnectWorkItem = workItem
        networkChangeQueue.asyncAfter(deadline: .now() + 1.0, execute: workItem)
    }

    func handleOpenVPNReachabilityChange(_ status: OpenVPNReachabilityStatus) {
        defer { lastOpenVPNReachabilityStatus = status }

        guard let previousStatus = lastOpenVPNReachabilityStatus else {
            return
        }

        guard previousStatus != status else {
            return
        }

        switch status {
        case .reachableViaWiFi, .reachableViaWWAN:
            scheduleOpenVPNReconnect(reason: "Reachability changed")
        default:
            break
        }
    }
#endif

    private func cancelPendingOpenVPNReconnect() {
        pendingOpenVPNReconnectWorkItem?.cancel()
        pendingOpenVPNReconnectWorkItem = nil
#if canImport(OpenVPNAdapter)
        lastOpenVPNReachabilityStatus = nil
#endif
    }

    private func cancelPendingNetworkChangeHandling() {
        pendingNetworkChangeWorkItem?.cancel()
        pendingNetworkChangeWorkItem = nil
        isApplyingNetworkChange = false
    }
}

private extension PacketTunnelProvider {
    func pathSignature(for path: Network.NWPath) -> String {
        var signatureComponents = [String(describing: path.status)]
        signatureComponents.append(path.isExpensive ? "exp" : "noexp")
        signatureComponents.append(path.isConstrained ? "con" : "nocon")

        // Ignore loopback and tunnel-style `.other` interfaces so Xray does not
        // react to its own utun lifecycle as if the physical uplink changed.
        let preferredTypes: [NWInterface.InterfaceType] = [.wiredEthernet, .wifi, .cellular]
        let externalInterfaces = path.availableInterfaces.filter { interface in
            interface.type == .wiredEthernet || interface.type == .wifi || interface.type == .cellular
        }

        let sortedInterfaces = externalInterfaces.sorted { lhs, rhs in
            if lhs.type == rhs.type {
                return lhs.index < rhs.index
            }

            let lhsOrder = preferredTypes.firstIndex(of: lhs.type) ?? preferredTypes.count
            let rhsOrder = preferredTypes.firstIndex(of: rhs.type) ?? preferredTypes.count

            if lhsOrder == rhsOrder {
                return lhs.index < rhs.index
            }

            return lhsOrder < rhsOrder
        }

        for interface in sortedInterfaces {
            let typeName: String
            switch interface.type {
            case .wiredEthernet: typeName = "ethernet"
            case .wifi: typeName = "wifi"
            case .cellular: typeName = "cellular"
            case .loopback, .other:
                continue
            @unknown default: typeName = "unknown"
            }
            signatureComponents.append("\(typeName):\(interface.index)")
        }

        // Include currently used interface preference ordering
        for type in preferredTypes {
            let usesType = path.usesInterfaceType(type)
            signatureComponents.append("uses-\(type):\(usesType)")
        }

        return signatureComponents.joined(separator: "|")
    }
}

extension WireGuardLogLevel {
  var osLogLevel: OSLogType {
    switch self {
    case .verbose:
      return .debug
    case .error:
      return .error
    }
  }
}

#if canImport(OpenVPNAdapter)
final class PacketTunnelFlowAdapter: NSObject, OpenVPNAdapterPacketFlow {
  private let flow: NEPacketTunnelFlow
  private var readLogCounter = 0
  private var writeLogCounter = 0

  init(flow: NEPacketTunnelFlow) {
    self.flow = flow
    super.init()
  }

  @objc(readPacketsWithCompletionHandler:)
  func readPackets(completionHandler: @escaping ([Data], [NSNumber]) -> Void) {
    flow.readPackets { packets, protocols in
#if os(macOS)
      if self.readLogCounter < 20, let firstPacket = packets.first, let firstProtocol = protocols.first {
        let prefix = firstPacket.prefix(12).map { String(format: "%02x", $0) }.joined()
        let header = Self.describePacketHeader(firstPacket)
        ovpnLog(.info, title: "FlowRead", message: "count=\(packets.count) proto0=\(firstProtocol) len0=\(firstPacket.count) prefix=\(prefix) \(header)")
        self.readLogCounter += 1
      }
#endif
      completionHandler(packets, protocols)
    }
  }

  @objc(writePackets:withProtocols:)
  func writePackets(_ packets: [Data], withProtocols protocols: [NSNumber]) -> Bool {
#if os(macOS)
    if writeLogCounter < 20, let firstPacket = packets.first, let firstProtocol = protocols.first {
      let prefix = firstPacket.prefix(12).map { String(format: "%02x", $0) }.joined()
      let header = Self.describePacketHeader(firstPacket)
      ovpnLog(.info, title: "FlowWrite", message: "count=\(packets.count) proto0=\(firstProtocol) len0=\(firstPacket.count) prefix=\(prefix) \(header)")
      writeLogCounter += 1
    }
#endif
    return flow.writePackets(packets, withProtocols: protocols)
  }

  private static func describePacketHeader(_ packet: Data) -> String {
    guard let versionNibble = packet.first.map({ Int($0 >> 4) }) else {
      return "ip=unknown"
    }

    if versionNibble == 4, packet.count >= 20 {
      let ihl = Int(packet[0] & 0x0f) * 4
      guard ihl >= 20, packet.count >= ihl else {
        return "ip=ipv4 malformed"
      }

      let proto = packet[9]
      let src = "\(packet[12]).\(packet[13]).\(packet[14]).\(packet[15])"
      let dst = "\(packet[16]).\(packet[17]).\(packet[18]).\(packet[19])"
      let l4Offset = ihl
      let ports: String
      if (proto == 6 || proto == 17) && packet.count >= l4Offset + 4 {
        let srcPort = (UInt16(packet[l4Offset]) << 8) | UInt16(packet[l4Offset + 1])
        let dstPort = (UInt16(packet[l4Offset + 2]) << 8) | UInt16(packet[l4Offset + 3])
        ports = "sport=\(srcPort) dport=\(dstPort)"
      } else {
        ports = "sport=- dport=-"
      }
      let protoName: String
      switch proto {
      case 1: protoName = "ICMP"
      case 6: protoName = "TCP"
      case 17: protoName = "UDP"
      default: protoName = "P\(proto)"
      }
      return "ip=ipv4 src=\(src) dst=\(dst) proto=\(protoName) \(ports)"
    }

    if versionNibble == 6, packet.count >= 40 {
      let proto = packet[6]
      func hex16(_ start: Int) -> String {
        let value = (UInt16(packet[start]) << 8) | UInt16(packet[start + 1])
        return String(format: "%x", value)
      }
      let src = stride(from: 8, to: 24, by: 2).map(hex16).joined(separator: ":")
      let dst = stride(from: 24, to: 40, by: 2).map(hex16).joined(separator: ":")
      let l4Offset = 40
      let ports: String
      if (proto == 6 || proto == 17) && packet.count >= l4Offset + 4 {
        let srcPort = (UInt16(packet[l4Offset]) << 8) | UInt16(packet[l4Offset + 1])
        let dstPort = (UInt16(packet[l4Offset + 2]) << 8) | UInt16(packet[l4Offset + 3])
        ports = "sport=\(srcPort) dport=\(dstPort)"
      } else {
        ports = "sport=- dport=-"
      }
      let protoName: String
      switch proto {
      case 58: protoName = "ICMPv6"
      case 6: protoName = "TCP"
      case 17: protoName = "UDP"
      default: protoName = "P\(proto)"
      }
      return "ip=ipv6 src=\(src) dst=\(dst) proto=\(protoName) \(ports)"
    }

    return "ip=v\(versionNibble) len=\(packet.count)"
  }
}

extension NEPacketTunnelFlow: OpenVPNAdapterPacketFlow {}
#endif

extension NEProviderStopReason {
  var amneziaDescription: String {
    switch self {
    case .none:
      return "No specific reason"
    case .userInitiated:
      return "The user stopped the NE"
    case .providerFailed:
      return "The NE failed to function correctly"
    case .noNetworkAvailable:
      return "No network connectivity is currently available"
    case .unrecoverableNetworkChange:
      return "The device’s network connectivity changed"
    case .providerDisabled:
      return "The NE was disabled"
    case .authenticationCanceled:
      return "The authentication process was canceled"
    case .configurationFailed:
      return "The VPNC is invalid"
    case .idleTimeout:
      return "The session timed out"
    case .configurationDisabled:
      return "The VPNC was disabled"
    case .configurationRemoved:
      return "The VPNC was removed"
    case .superceded:
      return "VPNC was superceded by a higher-priority VPNC"
    case .userLogout:
      return "The user logged out"
    case .userSwitch:
      return "The current console user changed"
    case .connectionFailed:
      return "The connection failed"
#if os(iOS)
    // .sleep/.appUpdate есть в iOS SDK (iOS 16+), но отсутствуют в macOS SDK (deployment target 11.0).
    // (.internalError убран — невалидный case NEProviderStopReason, его нет ни в iOS, ни в macOS SDK.)
    case .sleep:
      return "A stop reason indicating the VPNC enabled disconnect on sleep and the device went to sleep"
    case .appUpdate:
      return "appUpdat"
#endif
    @unknown default:
      return "@unknown default"
    }
  }
}

/// 28.12.2026: кто останавливает stealth-туннель (VLESS) и завершает процесс расширения. Претендентов два:
/// stopTunnel — остановку запросила система, и страховка — ядро не поднялось после смены сети, расширение сообщило
/// об этом системе, а она за секунду остановку не начала. Остановка и exit должны случиться ровно один раз,
/// поэтому их выполняет тот, кто занял первым; отметки меняются под одним замком.
final class NvoXrayShutdown {
    private let lock = NSLock()
    private var stopStarted = false   // система вошла в stopTunnel
    private var owned = false         // остановку и завершение процесса уже кто-то выполняет

    /// Система вошла в stopTunnel. true — остановку выполняет stopTunnel; false — её уже ведёт страховка.
    func claimForStop() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        stopStarted = true
        if owned { return false }
        owned = true
        return true
    }

    /// Страховка. true — остановку выполняет она; false — система уже вошла в stopTunnel.
    func claimForFailsafe() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        if stopStarted || owned { return false }
        owned = true
        return true
    }

    /// Система уже останавливает туннель.
    var hasStopStarted: Bool {
        lock.lock()
        defer { lock.unlock() }
        return stopStarted
    }
}

/// 07.10.2026: completionHandler остановки — ровно один раз (его могут позвать и обычный путь, и сторож).
private final class NvoStopOnce {
    private let lock = NSLock()
    private var done = false
    private let handler: () -> Void

    init(_ handler: @escaping () -> Void) { self.handler = handler }

    /// true — если вызвали именно сейчас (первый раз).
    @discardableResult
    func fire() -> Bool {
        lock.lock()
        if done {
            lock.unlock()
            return false
        }
        done = true
        lock.unlock()
        handler()
        return true
    }
}
