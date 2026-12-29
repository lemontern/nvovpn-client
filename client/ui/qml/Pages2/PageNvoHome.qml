import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

import PageEnum 1.0
import Style 1.0

import "./"
import "../Controls2"
import "../Controls2/TextTypes"
import "../Config"
import "../Components"

// Главный экран NvoVPN (ТЗ §12.3): одна огромная кнопка.
// Серый = выключено, спиннер = подключаем, зелёный = ЗАЩИТА ВКЛЮЧЕНА.
PageType {
    id: root

    // 23.09.2026: на тач-платформах MouseArea после тапа держит containsMouse=true до следующего касания —
    // из-за этого кольцо краснело, а щит прятался за квадратом «стоп». Наведение — только там, где есть мышь.
    readonly property bool knobHovered: knobMouse.containsMouse
                                        && Qt.platform.os !== "android" && Qt.platform.os !== "ios"

    readonly property bool connected: ConnectionController.isConnected
    readonly property bool busy: NvoApi.isBusy || ConnectionController.isConnectionInProgress
    // «Сессия активна» = подключено ИЛИ идёт установка/переустановка (Connecting/Reconnecting/Disconnecting).
    // У VLESS-CDN isConnected на миг мигает в false при пересоздании WS — тогда connected ложно false,
    // но isConnectionInProgress true → сессия ещё активна, тап должен ОТКЛЮЧАТЬ, а не «включать».
    // Используем isConnectionInProgress (состояние соединения), НЕ общий busy (тот включает и API-запросы).
    readonly property bool connectionActive: connected || ConnectionController.isConnectionInProgress
    // 29.12.2026: попытка подключения ждёт ответа сервера. Туннеля ещё нет (connectionActive ложно), а общий busy
    // истинен: раньше кнопка в это время была выключена, нажатие пропадало, и после ответа туннель поднимался.
    // Теперь нажатие в это время отменяет попытку.
    readonly property bool connectPending: NvoApi.connectPending

    // §12.7: авто-подключение при запуске, если включено в настройках. 29.12.2026: одно на запуск приложения, и
    // память об этом держит NvoApi (takeStartupAutoConnect), а не экран: экран создаётся заново при каждом возврате
    // на вкладку, и со своей памятью подключал человека снова — даже после нажатого им «Отключить».

    // 04.10.2026 (тикет 344, Xiaomi TV Stick): у пульта Android TV нет «мыши» — щит, выбор страны и ссылки были
    // обычными MouseArea вне цепочки фокуса FocusController, отключить VPN с пульта было нельзя. Теперь они
    // фокусируемые (isFocusable) и нажимаются кнопкой OK (Enter/Return). Рамку фокуса показываем там, где фокус
    // ведут клавиатурой или пультом: на компьютере и на Android TV (на телефоне — нет).
    readonly property bool keyboardFocusVisible: GC.isDesktop() || SettingsController.isOnTv()

    function toggleConnection() {
        // То же, что тап по щиту: пока сессия активна — отключить/отменить, иначе подключить.
        if (!(root.connectionActive || root.connectPending || !root.busy)) {
            return
        }
        if (root.connectionActive) {
            // Именно ByUser: осознанное отключение/отмена не должно уводить на VLESS, в отличие от обрыва.
            ConnectionController.closeConnectionByUser()
        } else if (root.connectPending) {
            // Туннеля ещё нет, снимать нечего: отменяется сама попытка, ответ сервера будет отброшен.
            NvoApi.cancelConnectAttempt()
        } else {
            NvoApi.connectToSelected()
        }
    }

    // На Android TV после открытия экрана фокус сразу на щите: PageType через 200 мс ставит фокус «по умолчанию»,
    // и без этого первое нажатие пульта уводило в настройки (верхний элемент).
    Timer {
        id: tvFocusTimer
        interval: 350
        repeat: false
        onTriggered: {
            if (!root.visible || !SettingsController.isOnTv()) {
                return
            }
            if (onboarding.visible) {
                onboarding.forceActiveFocus()
            } else {
                FocusController.setFocusItem(orbHost)
            }
        }
    }
    Connections {
        target: root
        function onVisibleChanged() {
            if (root.visible) {
                tvFocusTimer.restart()
            }
        }
    }

    // Таймер активной сессии: считаем время с момента подключения, сбрасываем при отключении.
    property int sessionSeconds: 0
    onConnectedChanged: {
        sessionSeconds = 0
        // In-App Review (Android): считаем успешные подключения; на 3-м NvoApi покажет
        // официальное окно оценки Google. На iOS/desktop вызов — no-op.
        if (connected) {
            NvoApi.registerSuccessfulConnection()
            // Если подключились через VLESS (фолбек по блокировке или режим «Всегда») — ненавязчиво сообщаем.
            if (NvoApi.lastConnectViaStealth)
                PageController.showNotificationMessage(qsTr("Подключено в режиме маскировки"))
        }
    }

    function formatDuration(s) {
        function p(n) { return (n < 10 ? "0" : "") + n }
        var h = Math.floor(s / 3600)
        var m = Math.floor((s % 3600) / 60)
        var sec = s % 60
        return (h > 0 ? p(h) + ":" : "") + p(m) + ":" + p(sec)
    }

    Timer {
        interval: 1000
        repeat: true
        running: root.connected
        onTriggered: root.sessionSeconds++
    }

    function currentCountryText() {
        // Google Play Metadata policy: слова «лучший/best» в UI трактуются как
        // рейтинговое утверждение (отказ 2026-07-07) — формулировки нейтральные.
        if (NvoApi.selectedServerId < 0)
            return qsTr("Авто (подбор сервера)")
        var idx = NvoServersModel.indexOfServerId(NvoApi.selectedServerId)
        var name = NvoServersModel.nameAt(idx)
        return name === "" ? qsTr("Авто (подбор сервера)") : name
    }

    function currentCountryCode() {
        if (NvoApi.selectedServerId < 0)
            return ""
        var idx = NvoServersModel.indexOfServerId(NvoApi.selectedServerId)
        return NvoServersModel.countryCodeAt(idx).toUpperCase()
    }

    Component.onCompleted: {
        tvFocusTimer.restart()
        if (NvoApi.isAuthenticated) {
            NvoApi.refreshServers()
            NvoApi.refreshUser()
        }
    }

    Connections {
        target: NvoApi

        function onSubscriptionRequired(message, reason) {
            // Бэкенд сам выдаёт авто-триал; сюда попадаем только при реальном отказе /connect.
            if (message && message.length > 0)
                PageController.showNotificationMessage(message)
            // email не подтверждён — остаёмся на главной с подсказкой (на сайт идти не нужно).
            if (reason === "email_unverified")
                return
            // 01.10.2026 (аудит A-18/M-13/D-26): лимит устройств или занятый адрес — подписка есть, экран подписки
            // («Подписка активна») только сбивал с толку. Текст сервера уже говорит, что сделать — остаёмся на главной.
            if (reason === "device_limit" || reason === "ip_used")
                return
            // нет тарифа/триал использован/др. — экран подписки (там продлить/пополнить).
            PageController.goToPage(PageEnum.PageNvoSubscription)
        }

        function onErrorOccurred(message) {
            PageController.showNotificationMessage(message)
        }

        // Серверы загрузились → если включён авто-коннект и есть подписка, подключаемся сами (§12.7).
        function onServersUpdated() {
            // Отметку запуска спрашиваем последней: она тратится, только когда остальные условия сошлись.
            if (SettingsController.isAutoConnectEnabled()
                    && NvoApi.hasSubscription
                    && !ConnectionController.isConnected
                    && !ConnectionController.isConnectionInProgress
                    && NvoApi.takeStartupAutoConnect()) {
                NvoApi.connectToSelectedAuto()   // помечаем как авто-старт: его ошибку не показываем диалогом
            }
        }
    }

    // ---- Верхняя строка: аккаунт ----
    RowLayout {
        id: topBar
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.topMargin: 16 + PageController.safeAreaTopMargin
        anchors.leftMargin: 20
        anchors.rightMargin: 20

        Text {
            text: "NvoVPN"
            color: NvoStyle.color.paleGray
            font.family: "PT Root UI VF"
            font.weight: 800
            font.pixelSize: 20
        }

        Item { Layout.fillWidth: true }

        ImageButtonType {
            image: "qrc:/images/controls/settings.svg"
            imageColor: NvoStyle.color.paleGray
            implicitWidth: 40
            implicitHeight: 40
            onClicked: PageController.goToPageSettings()
        }
    }

    // ---- Центр: огромная кнопка ----
    // 07.10.2026: колонка стоит по центру между шапкой и строкой подписки. Подключённая, она выше (бейдж,
    // «IP скрыт», «На связи»), и в невысоком окне Mac/Windows наезжала на «Подписка активна». Не помещается —
    // уменьшаем её целиком: scale не меняет implicitHeight, поэтому петли привязок нет.
    ColumnLayout {
        id: centerColumn
        readonly property real areaTop: topBar.y + topBar.height + 8
        readonly property real areaHeight: Math.max(1, subscriptionText.y - 8 - areaTop)
        x: 0
        y: areaTop + (areaHeight - implicitHeight) / 2
        scale: implicitHeight > areaHeight ? areaHeight / implicitHeight : 1
        spacing: 24
        width: parent.width

        // ---- Центр: анимированный орб (Canvas) — «дышит» в покое, сканирует при обходе, светится при защите ----
        Item {
            id: orbHost
            Layout.alignment: Qt.AlignHCenter
            implicitWidth: 280
            implicitHeight: 280

            // Пульт/клавиатура: щит в цепочке фокуса, OK (Enter/Return) = нажать щит.
            property bool isFocusable: true
            activeFocusOnTab: true
            Keys.onTabPressed: FocusController.nextKeyTabItem()
            Keys.onBacktabPressed: FocusController.previousKeyTabItem()
            Keys.onUpPressed: FocusController.nextKeyUpItem()
            Keys.onDownPressed: FocusController.nextKeyDownItem()
            Keys.onLeftPressed: FocusController.nextKeyLeftItem()
            Keys.onRightPressed: FocusController.nextKeyRightItem()
            Keys.onEnterPressed: root.toggleConnection()
            Keys.onReturnPressed: root.toggleConnection()

            // Рамка фокуса вокруг орба (только клавиатура/пульт).
            Rectangle {
                anchors.centerIn: parent
                width: Math.min(parent.width, parent.height) - 24
                height: width
                radius: width / 2
                color: "transparent"
                border.width: 3
                border.color: NvoStyle.color.paleGray
                visible: orbHost.activeFocus && root.keyboardFocusVisible
                z: 5
            }

            // Цвет орба по состоянию: зелёный = защита (красный при наведении = «отключить»),
            // фиолетовый = обход блокировки (VLESS), синий = обычное подключение (awg), фиолетовый приглушённый = покой.
            readonly property color orbColor: root.connected
                    ? (root.knobHovered ? NvoStyle.color.dangerRed : NvoStyle.color.connectedGreen)
                    : (root.busy ? (NvoApi.lastConnectViaStealth ? NvoStyle.color.nvoViolet : NvoStyle.color.nvoBlue)
                                 : NvoStyle.color.nvoViolet)
            property real t: 0

            // Драйвер анимации: чаще при коннекте, экономно в покое (батарея); пауза, когда экран не виден.
            Timer {
                interval: root.busy ? 16 : (root.connected ? 33 : 70)
                running: root.visible
                repeat: true
                onTriggered: { orbHost.t += root.busy ? 0.07 : 0.02; orb.requestPaint() }
            }

            Canvas {
                id: orb
                anchors.fill: parent
                antialiasing: true
                onPaint: {
                    var ctx = getContext("2d")
                    var w = width, h = height, cx = w / 2, cy = h / 2, R = 94
                    var c = orbHost.orbColor
                    var busy = root.busy, conn = root.connected, t = orbHost.t
                    ctx.reset()
                    ctx.clearRect(0, 0, w, h)
                    var breathe = 1 + Math.sin(t * (busy ? 2.2 : 1)) * (busy ? 0.03 : 0.015)
                    // внешнее свечение
                    var g = ctx.createRadialGradient(cx, cy, R * 0.2, cx, cy, R * 1.45 * breathe)
                    g.addColorStop(0, Qt.rgba(c.r, c.g, c.b, conn ? 0.30 : 0.20))
                    g.addColorStop(1, Qt.rgba(c.r, c.g, c.b, 0))
                    ctx.fillStyle = g
                    ctx.beginPath(); ctx.arc(cx, cy, R * 1.45 * breathe, 0, Math.PI * 2); ctx.fill()
                    // концентрические кольца
                    for (var i = 0; i < 3; i++) {
                        ctx.beginPath(); ctx.arc(cx, cy, R * (0.72 + i * 0.15) * breathe, 0, Math.PI * 2)
                        ctx.strokeStyle = Qt.rgba(c.r, c.g, c.b, 0.12 - i * 0.03); ctx.lineWidth = 1.5; ctx.stroke()
                    }
                    // основное кольцо
                    ctx.beginPath(); ctx.arc(cx, cy, R * breathe, 0, Math.PI * 2)
                    ctx.strokeStyle = Qt.rgba(c.r, c.g, c.b, 0.6); ctx.lineWidth = 3; ctx.stroke()
                    // внутренний диск
                    var gd = ctx.createRadialGradient(cx, cy - R * 0.3, 10, cx, cy, R * 0.92)
                    gd.addColorStop(0, conn ? "#163a2a" : "#221d3a")
                    gd.addColorStop(1, "#0e0c17")
                    ctx.beginPath(); ctx.arc(cx, cy, R * 0.92 * breathe, 0, Math.PI * 2); ctx.fillStyle = gd; ctx.fill()
                    // скан-дуга + орбитальная точка + центральный спиннер при подключении
                    if (busy) {
                        ctx.beginPath(); ctx.arc(cx, cy, R * breathe, t * 2.2, t * 2.2 + 1.1)
                        ctx.strokeStyle = c; ctx.lineWidth = 4; ctx.lineCap = "round"; ctx.stroke()
                        var a = t * 1.6
                        ctx.beginPath(); ctx.arc(cx + Math.cos(a) * R * 1.12, cy + Math.sin(a) * R * 1.12, 5, 0, Math.PI * 2)
                        ctx.fillStyle = c; ctx.fill()
                        ctx.beginPath(); ctx.arc(cx, cy, 22, t * 3, t * 3 + 4.2)
                        ctx.strokeStyle = c; ctx.lineWidth = 4; ctx.lineCap = "round"; ctx.stroke()
                    }
                    // пульс при защите
                    if (conn) {
                        var p = (t / (Math.PI * 2)) % 1
                        ctx.beginPath(); ctx.arc(cx, cy, R * (1 + p * 0.5), 0, Math.PI * 2)
                        ctx.strokeStyle = Qt.rgba(c.r, c.g, c.b, 0.4 * (1 - p)); ctx.lineWidth = 3; ctx.stroke()

                        // 23.09.2026: кардиолиния через весь круг — тот же приём, что на странице входа сайта.
                        // Рисуем ПОД щитом (Canvas лежит ниже картинок), поэтому линия красиво уходит за него.
                        ctx.lineWidth = 2; ctx.lineCap = "round"; ctx.lineJoin = "round"
                        ctx.strokeStyle = Qt.rgba(c.r, c.g, c.b, 0.85)
                        ctx.beginPath(); ctx.moveTo(0, cy)
                        var sp = [w * 0.14, w * 0.66]           // два всплеска: слева и справа от щита
                        for (var k = 0; k < sp.length; k++) {
                            var x = sp[k]
                            ctx.lineTo(x, cy)
                            ctx.lineTo(x + 7, cy - 10); ctx.lineTo(x + 14, cy + 13)
                            ctx.lineTo(x + 21, cy - 20); ctx.lineTo(x + 28, cy + 10); ctx.lineTo(x + 35, cy)
                        }
                        ctx.lineTo(w, cy); ctx.stroke()

                        // бегущий по линии огонёк — видно, что канал живой
                        var gx = ((t * 26) % (w + 120)) - 60
                        var gg = ctx.createRadialGradient(gx, cy, 0, gx, cy, 34)
                        gg.addColorStop(0, Qt.rgba(1, 1, 1, 0.55)); gg.addColorStop(1, Qt.rgba(1, 1, 1, 0))
                        ctx.fillStyle = gg
                        ctx.fillRect(gx - 34, cy - 12, 68, 24)
                    }
                }
            }

            // 23.09.2026: пока защита включена, от щита волнами расходятся его же слои — приём со
            // страницы входа сайта. Период у всех одинаковый (4500 мс), сдвиг по фазе даёт волну.
            Repeater {
                model: 3
                delegate: Image {
                    anchors.centerIn: parent
                    width: 104; height: 104
                    source: "qrc:/images/nvoShieldGlass.png"
                    sourceSize.width: 208; sourceSize.height: 208
                    fillMode: Image.PreserveAspectFit
                    visible: root.connected && !root.busy
                    opacity: 0

                    SequentialAnimation on scale {
                        running: root.connected && !root.busy
                        loops: Animation.Infinite
                        PauseAnimation { duration: index * 900 }
                        NumberAnimation { from: 1.0; to: 2.3; duration: 2700; easing.type: Easing.OutQuad }
                        PauseAnimation { duration: (2 - index) * 900 }
                    }
                    SequentialAnimation on opacity {
                        running: root.connected && !root.busy
                        loops: Animation.Infinite
                        PauseAnimation { duration: index * 900 }
                        NumberAnimation { from: 0.38; to: 0.0; duration: 2700; easing.type: Easing.InQuad }
                        PauseAnimation { duration: (2 - index) * 900 }
                    }
                }
            }

            // Центр: фирменный стеклянный щит. Виден всегда — и в покое, и при защите: знак бренда
            // должен быть на экране, а не подменяться квадратом. При наведении на десктопе поверх
            // щита появляется «стоп» — чтобы было видно, что нажатие отключит.
            Image {
                id: centerShield
                anchors.centerIn: parent
                width: 104; height: 104
                source: "qrc:/images/nvoShieldGlass.png"
                sourceSize.width: 208; sourceSize.height: 208
                fillMode: Image.PreserveAspectFit
                visible: !root.busy && !(root.connected && root.knobHovered)

                // Лёгкое «дыхание» под защитой — щит живой, но не отвлекает.
                SequentialAnimation on scale {
                    running: root.connected && !root.busy
                    loops: Animation.Infinite
                    NumberAnimation { from: 1.0; to: 1.05; duration: 1400; easing.type: Easing.InOutSine }
                    NumberAnimation { from: 1.05; to: 1.0; duration: 1400; easing.type: Easing.InOutSine }
                }
            }
            // Квадрат «стоп» при наведении на десктопе (на тач наведения нет — там подсказка текстом ниже).
            Rectangle {
                anchors.centerIn: parent
                width: 60; height: 60
                radius: 12
                color: NvoStyle.color.dangerRed
                visible: root.connected && !root.busy && root.knobHovered
            }

            scale: knobMouse.pressed ? 0.96 : 1.0
            Behavior on scale { NumberAnimation { duration: 120; easing.type: Easing.OutQuad } }

            MouseArea {
                id: knobMouse
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                // Пока сессия активна (подключено ИЛИ идёт установка/переустановка) — кнопка активна
                // ВСЕГДА, чтобы можно было отключить/отменить. У VLESS-CDN isConnected на миг мигает в
                // false при пересоздании WS; раньше `enabled: connected || !busy` в этот миг давал DISABLED
                // → тап «Отключить» проглатывался. Теперь опираемся на connectionActive.
                // 29.12.2026: и пока попытка ждёт ответа сервера — нажатие её отменяет.
                enabled: root.connectionActive || root.connectPending || !root.busy
                hoverEnabled: true
                onClicked: root.toggleConnection()
            }
        }

        // Статус под кнопкой (вынесен из круга — лого теперь занимает весь круг).
        Text {
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: 4
            horizontalAlignment: Text.AlignHCenter
            text: root.connected ? (root.knobHovered ? qsTr("Нажмите, чтобы отключить")
                                                            : qsTr("ЗАЩИТА ВКЛЮЧЕНА"))
                                 : (root.busy ? (NvoApi.lastConnectViaStealth ? qsTr("Обхожу блокировку…") : qsTr("Подключаем…"))
                                              // 05.10.2026 (тикет 353): «Подключиться бесплатно (2 дня)» было неправдой — такого
                                              // предложения нет (в РФ пробный день платный), а без связи с API приложение
                                              // показывало это и человеку с оплаченным пробным днём. Один нейтральный текст для всех.
                                              : qsTr("Нажмите, чтобы включить"))
            color: root.connected ? NvoStyle.color.connectedGreen : NvoStyle.color.paleGray
            font.family: "PT Root UI VF"
            font.weight: 800
            font.pixelSize: 20
        }

        // 23.09.2026: белый квадрат «стоп» убран ради фирменного щита, поэтому на тач-экранах
        // подсказываем словами — иначе непонятно, как отключить.
        Text {
            Layout.alignment: Qt.AlignHCenter
            horizontalAlignment: Text.AlignHCenter
            visible: root.connected && !root.busy && !root.knobHovered
            text: qsTr("нажмите на щит, чтобы отключить")
            color: NvoStyle.color.mutedGray
            font.pixelSize: 13
        }

        // Пока идёт обход блокировки — спокойно поясняем, что происходит (это на пару секунд дольше awg).
        Text {
            Layout.alignment: Qt.AlignHCenter
            horizontalAlignment: Text.AlignHCenter
            visible: root.busy && NvoApi.lastConnectViaStealth
            text: qsTr("Подключаемся через защищённый канал")
            color: NvoStyle.color.mutedGray
            font.pixelSize: 13
        }

        // Бейдж «Защищённый канал»: постоянно виден, когда подняли VLESS (обход блокировки или режим «Всегда»).
        // Даёт уверенность, что защищены именно там, где обычный VPN не смог пробиться.
        Rectangle {
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: 2
            visible: root.connected && NvoApi.lastConnectViaStealth
            implicitWidth: secureRow.implicitWidth + 28
            implicitHeight: 32
            radius: 16
            color: NvoStyle.color.onyxBlack
            border.width: 1
            border.color: NvoStyle.color.connectedGreenDeep

            RowLayout {
                id: secureRow
                anchors.centerIn: parent
                spacing: 6
                Text { text: "🔒"; font.pixelSize: 13 }
                Text {
                    text: qsTr("Защищённый канал")
                    color: NvoStyle.color.connectedGreen
                    font.pixelSize: 13
                    font.weight: 600
                }
            }
        }

        Text {
            Layout.alignment: Qt.AlignHCenter
            text: qsTr("Ваш интернет защищён, IP скрыт")
            color: NvoStyle.color.mutedGray
            font.pixelSize: 13
            visible: root.connected
        }

        // Длительность активной сессии (live-таймер).
        Text {
            Layout.alignment: Qt.AlignHCenter
            visible: root.connected
            text: qsTr("На связи: %1").arg(root.formatDuration(root.sessionSeconds))
            color: NvoStyle.color.connectedGreen
            font.family: "PT Root UI VF"
            font.weight: 700
            font.pixelSize: 15
        }

        // ---- Выбор страны ----
        Rectangle {
            id: countryPill
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: 8
            implicitWidth: countryRow.implicitWidth + 40
            implicitHeight: 56
            radius: 28
            color: NvoStyle.color.onyxBlack
            border.width: activeFocus && root.keyboardFocusVisible ? 3 : 1
            border.color: activeFocus && root.keyboardFocusVisible ? NvoStyle.color.paleGray : NvoStyle.color.slateGray

            // Пульт/клавиатура: в цепочке фокуса, пока выбор доступен (как и для мыши — не во время подключения).
            property bool isFocusable: !root.busy && !root.connected
            activeFocusOnTab: isFocusable
            Keys.onTabPressed: FocusController.nextKeyTabItem()
            Keys.onBacktabPressed: FocusController.previousKeyTabItem()
            Keys.onUpPressed: FocusController.nextKeyUpItem()
            Keys.onDownPressed: FocusController.nextKeyDownItem()
            Keys.onLeftPressed: FocusController.nextKeyLeftItem()
            Keys.onRightPressed: FocusController.nextKeyRightItem()
            Keys.onEnterPressed: if (isFocusable) PageController.goToPage(PageEnum.PageNvoCountries)
            Keys.onReturnPressed: if (isFocusable) PageController.goToPage(PageEnum.PageNvoCountries)

            RowLayout {
                id: countryRow
                anchors.centerIn: parent
                spacing: 10

                Text {
                    visible: root.currentCountryCode() === ""
                    text: "⚡"
                    font.pixelSize: 22
                }

                Image {
                    visible: root.currentCountryCode() !== ""
                    source: visible ? "qrc:/countriesFlags/images/flagKit/" + root.currentCountryCode() + ".svg" : ""
                    sourceSize.width: 28
                    Layout.preferredWidth: 28
                    Layout.preferredHeight: 21
                    fillMode: Image.PreserveAspectFit
                }

                Text {
                    text: root.currentCountryText()
                    color: NvoStyle.color.paleGray
                    font.pixelSize: 16
                    font.weight: 600
                }

                Text { text: "›"; color: NvoStyle.color.mutedGray; font.pixelSize: 22 }
            }

            MouseArea {
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                enabled: !root.busy && !root.connected
                onClicked: PageController.goToPage(PageEnum.PageNvoCountries)
            }
        }

        // ---- «Плохо подключается?» → Максимальная надёжность (всегда через защищённый канал) ----
        // Спрятано до нужды (§12.3 — одна кнопка): обычным юзерам не мешает, а тем, у кого режут всё,
        // даёт понятный человеческий переключатель без слов «stealth / VLESS / протокол».
        ColumnLayout {
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: 4
            spacing: 8
            visible: !root.connected && !root.busy

            // Режим «Авто»: ненавязчивая ссылка — предлагаем максимальную надёжность одной строкой.
            Text {
                id: reliLink
                Layout.alignment: Qt.AlignHCenter
                visible: NvoApi.stealthMode !== 2
                text: qsTr("Плохо подключается? →")
                color: activeFocus && root.keyboardFocusVisible ? NvoStyle.color.paleGray : NvoStyle.color.mutedGray
                font.pixelSize: 14
                font.underline: reliMouse.containsMouse || (activeFocus && root.keyboardFocusVisible)

                function activate() {
                    NvoApi.stealthMode = 2
                    PageController.showNotificationMessage(
                        qsTr("Максимальная надёжность включена — всегда через защищённый канал"))
                }

                property bool isFocusable: visible
                activeFocusOnTab: visible
                Keys.onTabPressed: FocusController.nextKeyTabItem()
                Keys.onBacktabPressed: FocusController.previousKeyTabItem()
                Keys.onUpPressed: FocusController.nextKeyUpItem()
                Keys.onDownPressed: FocusController.nextKeyDownItem()
                Keys.onLeftPressed: FocusController.nextKeyLeftItem()
                Keys.onRightPressed: FocusController.nextKeyRightItem()
                Keys.onEnterPressed: activate()
                Keys.onReturnPressed: activate()

                MouseArea {
                    id: reliMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: reliLink.activate()
                }
            }

            // Включённый режим максимальной надёжности — спокойная плашка с возможностью вернуть «Авто».
            Rectangle {
                id: reliChip
                Layout.alignment: Qt.AlignHCenter
                visible: NvoApi.stealthMode === 2
                implicitWidth: reliRow.implicitWidth + 32
                implicitHeight: 44
                radius: 22
                color: NvoStyle.color.onyxBlack
                border.width: activeFocus && root.keyboardFocusVisible ? 3 : 1
                border.color: activeFocus && root.keyboardFocusVisible ? NvoStyle.color.paleGray : NvoStyle.color.connectedGreenDeep

                function activate() {
                    NvoApi.stealthMode = 1
                    PageController.showNotificationMessage(
                        qsTr("Обычный режим — защита включится сама при блокировке"))
                }

                property bool isFocusable: visible
                activeFocusOnTab: visible
                Keys.onTabPressed: FocusController.nextKeyTabItem()
                Keys.onBacktabPressed: FocusController.previousKeyTabItem()
                Keys.onUpPressed: FocusController.nextKeyUpItem()
                Keys.onDownPressed: FocusController.nextKeyDownItem()
                Keys.onLeftPressed: FocusController.nextKeyLeftItem()
                Keys.onRightPressed: FocusController.nextKeyRightItem()
                Keys.onEnterPressed: activate()
                Keys.onReturnPressed: activate()

                RowLayout {
                    id: reliRow
                    anchors.centerIn: parent
                    spacing: 8
                    Text { text: "🛡"; font.pixelSize: 16 }
                    Text {
                        text: qsTr("Максимальная надёжность")
                        color: NvoStyle.color.connectedGreen
                        font.pixelSize: 14
                        font.weight: 600
                    }
                    Text { text: "✕"; color: NvoStyle.color.mutedGray; font.pixelSize: 14 }
                }
                MouseArea {
                    anchors.fill: parent
                    cursorShape: Qt.PointingHandCursor
                    onClicked: reliChip.activate()
                }
            }
        }
    }

    // ---- Онбординг: одно обучающее окно при первом запуске (§12.8) ----
    Rectangle {
        id: onboarding
        anchors.fill: parent
        z: 100
        visible: NvoApi.isAuthenticated && !NvoApi.onboardingDone
        color: Qt.rgba(0, 0, 0, 0.82)

        MouseArea {
            anchors.fill: parent
            onClicked: NvoApi.setOnboardingDone()
        }

        // Пульт/клавиатура: окно закрывается любой кнопкой (на Android TV тапнуть «в любом месте» нечем),
        // после этого фокус — на щит.
        Keys.onPressed: function(event) {
            event.accepted = true
            NvoApi.setOnboardingDone()
            if (SettingsController.isOnTv()) {
                FocusController.setFocusItem(orbHost)
            }
        }
        onVisibleChanged: {
            if (visible && SettingsController.isOnTv()) {
                forceActiveFocus()
            }
        }

        ColumnLayout {
            anchors.centerIn: parent
            width: parent.width
            spacing: 24

            Text {
                Layout.alignment: Qt.AlignHCenter
                text: "👆"
                font.pixelSize: 64
            }
            Text {
                Layout.fillWidth: true
                Layout.leftMargin: 32
                Layout.rightMargin: 32
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                text: qsTr("Нажмите большую кнопку —\nи вы под защитой")
                color: "white"
                font.family: "PT Root UI VF"
                font.weight: 700
                font.pixelSize: 24
            }
            Text {
                Layout.alignment: Qt.AlignHCenter
                text: qsTr("Нажмите в любом месте, чтобы продолжить")
                color: NvoStyle.color.mutedGray
                font.pixelSize: 15
            }
        }
    }

    // ---- Низ: статус подписки ----
    Text {
        id: subscriptionText
        anchors.bottom: parent.bottom
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottomMargin: 24 + PageController.safeAreaBottomMargin
        horizontalAlignment: Text.AlignHCenter
        color: activeFocus && root.keyboardFocusVisible ? NvoStyle.color.paleGray : NvoStyle.color.mutedGray
        font.underline: activeFocus && root.keyboardFocusVisible
        font.pixelSize: 13

        // Пульт/клавиатура: OK открывает экран подписки.
        property bool isFocusable: true
        activeFocusOnTab: true
        Keys.onTabPressed: FocusController.nextKeyTabItem()
        Keys.onBacktabPressed: FocusController.previousKeyTabItem()
        Keys.onUpPressed: FocusController.nextKeyUpItem()
        Keys.onDownPressed: FocusController.nextKeyDownItem()
        Keys.onLeftPressed: FocusController.nextKeyLeftItem()
        Keys.onRightPressed: FocusController.nextKeyRightItem()
        Keys.onEnterPressed: PageController.goToPage(PageEnum.PageNvoSubscription)
        Keys.onReturnPressed: PageController.goToPage(PageEnum.PageNvoSubscription)
        text: {
            if (!NvoApi.hasSubscription)
                return qsTr("Подписка неактивна")
            if (NvoApi.subscriptionDaysRemaining > 0)
                return qsTr("Подписка активна, осталось %1 дн.").arg(NvoApi.subscriptionDaysRemaining)
            return qsTr("Подписка активна")
        }

        MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: PageController.goToPage(PageEnum.PageNvoSubscription)
        }
    }
}
