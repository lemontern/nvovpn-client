import Darwin
import Foundation
import NetworkExtension

enum XrayErrors: Error {
    case noXrayConfig
    case xrayConfigIsWrong
    case cantSaveXrayConfig
    case cantParseListenAndPort
    case cantAcquireLocalPort
    case cantSaveHevSocksConfig
}

extension Constants {
    static let cachesDirectory: URL = {
        if let cachesDirectoryURL = FileManager.default.urls(for: .cachesDirectory,
                                                             in: .userDomainMask).first {
            return cachesDirectoryURL
        } else {
            fatalError("Unable to retrieve caches directory.")
        }
    }()
}

extension PacketTunnelProvider {
    /// TCP port chosen by the OS on IPv6 loopback (::1), matching inbound listen address.
    private func acquireFreeLocalPort() throws -> Int {
        let fd = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP)
        guard fd != -1 else {
            throw XrayErrors.cantAcquireLocalPort
        }
        defer { close(fd) }
        var reuse: Int32 = 1
        _ = setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, socklen_t(MemoryLayout<Int32>.size))
        var addr = sockaddr_in6()
        addr.sin6_len = UInt8(MemoryLayout<sockaddr_in6>.size)
        addr.sin6_family = sa_family_t(AF_INET6)
        addr.sin6_port = in_port_t(0).bigEndian
        addr.sin6_addr = in6addr_loopback
        addr.sin6_scope_id = 0
        let bindResult = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { p in
                bind(fd, p, socklen_t(MemoryLayout<sockaddr_in6>.size))
            }
        }
        guard bindResult == 0 else {
            throw XrayErrors.cantAcquireLocalPort
        }
        var bound = sockaddr_in6()
        var len = socklen_t(MemoryLayout<sockaddr_in6>.size)
        let gr = withUnsafeMutablePointer(to: &bound) { p in
            p.withMemoryRebound(to: sockaddr.self, capacity: 1) { bp in
                getsockname(fd, bp, &len)
            }
        }
        guard gr == 0 else {
            throw XrayErrors.cantAcquireLocalPort
        }
        return Int(bound.sin6_port.byteSwapped)
    }

    private func applyXraySplitTunnel(_ xrayConfig: XrayConfig,
                                      settings: NEPacketTunnelNetworkSettings) {
        guard let splitTunnelType = xrayConfig.splitTunnelType else {
            return
        }

        guard let splitTunnelSites = xrayConfig.splitTunnelSites else {
            xrayLog(.error, message: "Split tunnel sites are not set")
            return
        }

        if splitTunnelType == 1 {
            var ipv4IncludedRoutes = [NEIPv4Route]()

            for allowedIPString in splitTunnelSites {
                if let allowedIP = IPAddressRange(from: allowedIPString) {
                    ipv4IncludedRoutes.append(NEIPv4Route(
                        destinationAddress: "\(allowedIP.address)",
                        subnetMask: "\(allowedIP.subnetMask())"))
                }
            }

            settings.ipv4Settings?.includedRoutes = ipv4IncludedRoutes
        } else if splitTunnelType == 2 {
            var ipv4ExcludedRoutes = [NEIPv4Route]()

            for excludedIPString in splitTunnelSites {
                if let excludedIP = IPAddressRange(from: excludedIPString) {
                    ipv4ExcludedRoutes.append(NEIPv4Route(
                        destinationAddress: "\(excludedIP.address)",
                        subnetMask: "\(excludedIP.subnetMask())"))
                }
            }

            settings.ipv4Settings?.excludedRoutes = ipv4ExcludedRoutes
        }
    }

    func startXray(completionHandler: @escaping (Error?) -> Void) {

        // Xray configuration
        guard let protocolConfiguration = self.protocolConfiguration as? NETunnelProviderProtocol,
              let providerConfiguration = protocolConfiguration.providerConfiguration,
              let configData = providerConfiguration[Constants.xrayConfigKey] as? Data else {
            xrayLog(.error, message: "Can't get xray configuration")
            completionHandler(XrayErrors.noXrayConfig)
            return
        }

        // Tunnel settings
        // 01.10.2026 (аудит M-5/D-11): было false → у туннеля не было IPv6-маршрута, и в dual-stack сети (LTE с IPv6)
        // IPv6-трафик шёл мимо VPN с адресом оператора. Теперь IPv6 заворачивается в tun; что hev/xray с ним не могут —
        // отбрасывается (быстрый отказ → приложения уходят на IPv4), но наружу мимо туннеля не уходит.
        let ipv6Enabled = true
        let hideVPNIcon = false

        let settings = NEPacketTunnelNetworkSettings(tunnelRemoteAddress: "254.1.1.1")
        settings.mtu = 9000

        settings.ipv4Settings = {
            let settings = NEIPv4Settings(addresses: ["198.18.0.1"], subnetMasks: ["255.255.0.0"])
            settings.includedRoutes = [NEIPv4Route.default()]
            return settings
        }()

        settings.ipv6Settings = {
            guard ipv6Enabled else {
                return nil
            }
            let settings = NEIPv6Settings(addresses: ["fd6e:a81b:704f:1211::1"], networkPrefixLengths: [64])
            settings.includedRoutes = [NEIPv6Route.default()]
            if hideVPNIcon {
                settings.excludedRoutes = [NEIPv6Route(destinationAddress: "::", networkPrefixLength: 128)]
            }
            return settings
        }()

        do {
            let xrayConfig = try JSONDecoder().decode(XrayConfig.self,
                                                      from: configData)

            var dnsArray = [String]()
            if let dns1 = xrayConfig.dns1 {
                dnsArray.append(dns1)
            }
            if let dns2 = xrayConfig.dns2 {
                dnsArray.append(dns2)
            }

            settings.dnsSettings = !dnsArray.isEmpty
            ? NEDNSSettings(servers: dnsArray)
            : NEDNSSettings(servers: ["1.1.1.1"])
            applyXraySplitTunnel(xrayConfig, settings: settings)

            let xrayConfigData = xrayConfig.config.data(using: .utf8)

            guard let xrayConfigData else {
                xrayLog(.error, message: "Can't encode config to data")
                completionHandler(XrayErrors.xrayConfigIsWrong)
                return
            }

            let jsonDict = try JSONSerialization.jsonObject(with: xrayConfigData,
                                                            options: []) as? [String: Any]

            guard var jsonDict else {
                xrayLog(.error, message: "Can't parse address and port for hevSocks")
                completionHandler(XrayErrors.cantParseListenAndPort)
                return
            }

            let port = try acquireFreeLocalPort()
            let address = "::1"

            // Extract existing SOCKS5 credentials or generate new ones per session.
            let socksCredentials = ensureInboundAuth(jsonDict: &jsonDict, port: port, address: address)

            let updatedData = try JSONSerialization.data(withJSONObject: jsonDict, options: [])
            // 07.10.2026: запоминаем — смена сети перезапустит ядро xray с этим же конфигом (тот же порт и учётка hev).
            self.lastXrayConfigData = updatedData

            setTunnelNetworkSettings(settings) { [weak self] error in
                if let error {
                    completionHandler(error)
                    return
                }

                self?.updateActiveInterfaceIndexForCurrentPath()

                // Launch xray
                self?.setupAndStartXray(configData: updatedData) { xrayError in
                    if let xrayError {
                        completionHandler(xrayError)
                        return
                    }

                    // Launch hevSocks
                    self?.setupAndRunTun2socks(configData: updatedData,
                                               address: address,
                                               port: port,
                                               username: socksCredentials.username,
                                               password: socksCredentials.password,
                                               completionHandler: completionHandler)
                }
            }
        } catch {
            completionHandler(error)
            return
        }
    }

    /// 07.10.2026: смена сети на stealth-туннеле — перезапуск ТОЛЬКО ядра xray с последним конфигом (тот же
    /// локальный SOCKS-порт и учётка), без hev-socks5-tunnel: его повторный запуск в одном процессе роняет
    /// расширение (см. handle(networkChange:)). Нет конфига (не стартовали) — ничего не делаем.
    func restartXrayCoreForNetworkChange(completionHandler: @escaping (Error?) -> Void) {
        guard let configData = lastXrayConfigData else {
            completionHandler(nil)
            return
        }
        // 28.12.2026: система уже останавливает туннель — ядро заново не поднимаем. Этот вызов мог стоять в очереди
        // с момента смены сети: stopTunnel отменяет только ту обработку, которая ещё не началась.
        if xrayShutdown.hasStopStarted {
            completionHandler(nil)
            return
        }
        if let err = amnezia_xray_stop() {
            xrayLog(.error, message: "amnezia_xray_stop (network change): \(String(cString: err))")
            amnezia_xray_free(UnsafeMutableRawPointer(err))
        }
        setupAndStartXray(configData: configData) { error in
            if error != nil {
                // 28.12.2026: ядро не поднялось. Вызвавший сообщит об этом системе (cancelTunnelWithError), но
                // остановит ли она после этого туннель сама, не установлено. А hev-socks5-tunnel второго запуска
                // в том же процессе не переживает (см. stopTunnel), поэтому процесс с неработающим туннелем оставлять
                // нельзя. Даём системе секунду: вошла в stopTunnel — остановку выполнит он; не вошла — делаем то
                // же, что ветка остановки VLESS: stopXray, пауза, exit.
                DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + 1.0) {
                    guard self.xrayShutdown.claimForFailsafe() else { return }
                    xrayLog(.error, message: "Xray core did not restart and the system did not stop the tunnel, stopping here")
                    self.stopXray {
                        DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + 0.2) {
                            exit(0)
                        }
                    }
                }
            }
            completionHandler(error)
        }
    }

    func stopXray(completionHandler: () -> Void) {
        Socks5Tunnel.quit()
        if let err = amnezia_xray_stop() {
            xrayLog(.error, message: "amnezia_xray_stop: \(String(cString: err))")
            amnezia_xray_free(UnsafeMutableRawPointer(err))
        }
        completionHandler()
    }

    /// Статус stealth-туннеля (xray). У hev-socks5-tunnel своей статистики нет, поэтому берём
    /// счётчики самого utun-интерфейса. Рукопожатия у xray нет — отдаём -1, приложение для
    /// не-WireGuard протоколов это значение не использует.
    func handleXrayStatusMessage(_ messageData: Data, completionHandler: ((Data?) -> Void)? = nil) {
        guard let completionHandler = completionHandler else { return }

        var rx: UInt64 = 0
        var tx: UInt64 = 0
        if let name = Socks5Tunnel.interfaceName, let counters = nvoInterfaceCounters(name) {
            rx = counters.rx
            tx = counters.tx
        }

        let response: [String: Any] = [
            "rx_bytes": String(rx),
            "tx_bytes": String(tx),
            "last_handshake_time_sec": Int64(-1)
        ]
        completionHandler(try? JSONSerialization.data(withJSONObject: response, options: []))
    }

    func sockCallback(fd: uintptr_t) {
        nvoBindSocketToActiveInterface(fd)
    }

    private struct SocksCredentials {
        let username: String
        let password: String
    }

    private func indexOfSocksInbound(in inboundsArray: [[String: Any]]) -> Int? {
        for (i, inbound) in inboundsArray.enumerated() {
            guard let proto = inbound["protocol"] as? String else { continue }
            if proto.caseInsensitiveCompare("socks") == .orderedSame {
                return i
            }
        }
        return nil
    }

    // Returns existing SOCKS5 credentials from the inbound config, or generates and injects
    // new random ones. Also sets port and address on the socks inbound entry.
    private func ensureInboundAuth(jsonDict: inout [String: Any], port: Int, address: String) -> SocksCredentials {
        var inboundsArray = jsonDict["inbounds"] as? [[String: Any]] ?? []

        if let socksIdx = indexOfSocksInbound(in: inboundsArray) {
            var inbound = inboundsArray[socksIdx]
            inbound["port"] = port
            inbound["listen"] = address

            var settings = inbound["settings"] as? [String: Any] ?? [:]
            if let accounts = settings["accounts"] as? [[String: Any]],
               let first = accounts.first,
               let user = first["user"] as? String, !user.isEmpty,
               let pass = first["pass"] as? String, !pass.isEmpty {
                // Re-use existing credentials, but always enforce auth mode in case the
                // imported config had accounts but auth: "noauth" (or no auth field).
                settings["auth"] = "password"
                inbound["settings"] = settings
                inboundsArray[socksIdx] = inbound
                jsonDict["inbounds"] = inboundsArray
                return SocksCredentials(username: user, password: pass)
            }

            // Generate new random credentials for this session
            let user = UUID().uuidString.replacingOccurrences(of: "-", with: "").lowercased().prefix(16)
            let pass = UUID().uuidString.replacingOccurrences(of: "-", with: "").lowercased()
            settings["auth"] = "password"
            settings["accounts"] = [["user": String(user), "pass": pass]]
            inbound["settings"] = settings
            inboundsArray[socksIdx] = inbound
            jsonDict["inbounds"] = inboundsArray
            return SocksCredentials(username: String(user), password: pass)
        }

        // Fallback: no socks inbound — generate credentials but can't inject
        let user = UUID().uuidString.replacingOccurrences(of: "-", with: "").lowercased().prefix(16)
        let pass = UUID().uuidString.replacingOccurrences(of: "-", with: "").lowercased()
        return SocksCredentials(username: String(user), password: pass)
    }

    private func setupAndStartXray(configData: Data,
                                   completionHandler: @escaping (Error?) -> Void) {
        // Пишем конфиг на диск для диагностики; движок конфигурируется СОДЕРЖИМЫМ (не путём).
        let path = Constants.cachesDirectory.appendingPathComponent("config.json", isDirectory: false).path
        FileManager.default.createFile(atPath: path, contents: configData)

        guard let configString = String(data: configData, encoding: .utf8) else {
            xrayLog(.error, message: "Can't decode xray config to string")
            completionHandler(XrayErrors.xrayConfigIsWrong)
            return
        }

        updateActiveInterfaceIndexForCurrentPath()

        // Колбэк защиты сокетов xray от петли маршрутизации (bind исходящих к активному интерфейсу).
        // Указатель на провайдера сюда НЕ передаётся: xray зовёт колбэк из своих потоков и после
        // остановки туннеля, а провайдер к тому моменту уже освобождён — это роняло расширение
        // (см. nvoBindSocketToActiveInterface). Контекстом отдаём вечно живущий бокс индекса,
        // сам колбэк его не читает.
        let ctx = nvoIfaceIdxContext()
        let cb: amnezia_xray_sockcallback = { (fd, _) in
            nvoBindSocketToActiveInterface(fd)
        }
        if let err = amnezia_xray_setsockcallback(cb, ctx) {
            let msg = String(cString: err); amnezia_xray_free(UnsafeMutableRawPointer(err))
            xrayLog(.error, message: "amnezia_xray_setsockcallback: \(msg)")
            completionHandler(XrayErrors.xrayConfigIsWrong)
            return
        }

        // 17.09.2026: журнал движка xray → os_log (категория Xray). Без обработчика xray-core пишет в stdout
        // расширения, которого на iOS не видно нигде: «Подключено, но трафика нет» было не разобрать даже по
        // журналу телефона. Регистрировать до amnezia_xray_configure — лог-приложение создаётся в core.New.
        // Уровень — по умолчанию xray (warning): ошибки дозвона/REALITY видны, построчного шума нет.
        let logCb: amnezia_xray_loghandler = { msg, _ in
            guard let msg else { return }
            xrayLog(.default, message: String(cString: msg))
        }
        amnezia_xray_setloghandler(logCb, nil)

        // amnezia_xray_configure принимает содержимое конфига как C-строку (JSON).
        var cfg = Array(configString.utf8CString)
        if let err = amnezia_xray_configure(&cfg) {
            let msg = String(cString: err); amnezia_xray_free(UnsafeMutableRawPointer(err))
            xrayLog(.error, message: "amnezia_xray_configure: \(msg)")
            completionHandler(XrayErrors.xrayConfigIsWrong)
            return
        }

        if let err = amnezia_xray_start() {
            let msg = String(cString: err); amnezia_xray_free(UnsafeMutableRawPointer(err))
            xrayLog(.error, message: "amnezia_xray_start: \(msg)")
            completionHandler(XrayErrors.xrayConfigIsWrong)
            return
        }

        completionHandler(nil)
        xrayLog(.info, message: "Xray started")
    }

    private func setupAndRunTun2socks(configData: Data,
                                      address: String,
                                      port: Int,
                                      username: String,
                                      password: String,
                                      completionHandler: @escaping (Error?) -> Void) {
        let config = """
        tunnel:
          mtu: 9000
        socks5:
          port: \(port)
          address: \(address)
          username: \(username)
          password: \(password)
          udp: 'udp'
        misc:
          task-stack-size: 20480
          connect-timeout: 5000
          read-write-timeout: 60000
          log-file: stderr
          log-level: error
          limit-nofile: 65535
        """

        let configurationFilePath = Constants.cachesDirectory.appendingPathComponent("config.yml", isDirectory: false).path
        guard FileManager.default.createFile(atPath: configurationFilePath, contents: config.data(using: .utf8)!) else {
            xrayLog(.info, message: "Cant save hevSocks configuration")
            completionHandler(XrayErrors.cantSaveHevSocksConfig)
            return
        }

        DispatchQueue.global().async {
            xrayLog(.info, message: "Hev socks started")
            completionHandler(nil)
            Socks5Tunnel.run(withConfig: configurationFilePath)
        }
    }
}
