import QtQuick
import DcUi.Params

// The BGM players (protocol.md 5.12), like the sampler page: tabs for players 1-4, then what plays,
// the controls, repeat / shuffle and the mixer tracks it plays into on the left, and the queue on the
// right (below on narrow screens). Songs come from the media client's server or a path on the
// engine's PC. Other screens open this page on one player with Media.openPlayer(n).
Item {
    id: page
    readonly property bool swipeable: false // the position bar is dragged sideways
    readonly property int player: Media.currentPlayer >= 1 && Media.currentPlayer <= 4 ? Media.currentPlayer : 1
    readonly property string base: "/player/" + player
    readonly property var queue: Media.queueOf(queue_.value)
    readonly property bool playing: state_.value === "playing" || state_.value === "buffering"
    readonly property bool narrow: width < 900

    function call(method, args) {
        params.call(page.base + "/" + method, args || {}, (ok, v) => { if (!ok) Sheets.toast.show(String(v)) })
    }
    function addFromServer() {
        const b = base
        Sheets.server.open({ title: "プレーヤー " + player + " に曲を追加", roots: ["music", "files", "video"], exts: Media.songExts, many: true },
                           items => params.call(b + "/enqueue", { items: JSON.stringify(items) },
                                                (ok, v) => { if (!ok) Sheets.toast.show(String(v)) }))
    }
    function addPath() {
        Sheets.text.open("エンジンの PC の曲のパス", "", t => {
            const p = String(t).trim()
            if (p !== "") page.call("enqueue", { items: p })
        })
    }
    // A new stereo track whose input is this player (offered while no track plays it).
    property int pendingTrackPlayer: 0
    function addTrack() {
        pendingTrackPlayer = player
        tracks.addTrack(2)
    }
    Connections {
        target: tracks
        function onTrackAdded(row) {
            if (page.pendingTrackPlayer > 0) tracks.setInput(row, "player", String(page.pendingTrackPlayer), 1)
            page.pendingTrackPlayer = 0
        }
    }
    function openDemo(name) {
        const m = /^player([1-4])$/.exec(name)
        if (m) Media.currentPlayer = Number(m[1])
    }

    Param { id: queue_; path: page.base + "/queue" }
    Param { id: state_; path: page.base + "/state" }
    Param { id: index_; path: page.base + "/index" }
    Param { id: position_; path: page.base + "/position_ms" }
    Param { id: duration_; path: page.base + "/duration_ms" }
    Param { id: songTitle; path: page.base + "/title" }
    Param { id: artist_; path: page.base + "/artist" }
    Param { id: error_; path: page.base + "/error" }
    Param { id: linkState; path: "/media_server/state" }

    // --- player tabs ---
    Row {
        id: tabs
        anchors { top: parent.top; left: parent.left; right: parent.right; margins: 12 }
        spacing: 6
        Repeater {
            model: 4
            delegate: Rectangle {
                id: tab
                required property int index
                readonly property int num: index + 1
                readonly property bool current: page.player === num
                objectName: "playerTab_" + num
                width: (tabs.width - 3 * tabs.spacing) / 4
                height: 56
                radius: Theme.radius
                color: current ? Theme.accentDim : tabTap.pressed ? Theme.controlPressed : Theme.control
                border.width: current ? 1 : 0
                border.color: Theme.accent
                Param { id: tState; path: "/player/" + tab.num + "/state" }
                Param { id: tTitle; path: "/player/" + tab.num + "/title" }
                Column {
                    anchors { left: parent.left; right: parent.right; verticalCenter: parent.verticalCenter; margins: 8 }
                    Text {
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        elide: Text.ElideRight
                        color: tState.value === "error" || tState.value === "waiting" ? Theme.warn : "white"
                        font.pixelSize: 15
                        font.bold: tab.current
                        text: (tState.value === "playing" || tState.value === "buffering" ? "▶ "
                               : tState.value === "paused" ? "⏸ " : tState.value === "error" || tState.value === "waiting" ? "! " : "")
                              + "プレーヤー " + tab.num
                    }
                    Text {
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        elide: Text.ElideRight
                        color: Theme.subText
                        font.pixelSize: 11
                        text: tTitle.value || Media.playerStateText(tState.value)
                    }
                }
                TapHandler { id: tabTap; onTapped: Media.currentPlayer = tab.num }
            }
        }
    }

    // --- left: now playing, controls, mixer tracks ---
    Flickable {
        id: controlsPane
        objectName: "playerControls"
        anchors { top: tabs.bottom; left: parent.left; topMargin: 12; leftMargin: 12 }
        width: page.narrow ? page.width - 24 : Math.min(520, (page.width - 36) * 0.48)
        height: page.narrow ? Math.min(contentHeight, (page.height - tabs.height - 36) * 0.6) : page.height - tabs.height - 36
        contentHeight: controls.height
        clip: true
        interactive: contentHeight > height
        boundsBehavior: Flickable.StopAtBounds

        Column {
            id: controls
            width: controlsPane.width
            spacing: 10

            // now playing
            Rectangle {
                width: parent.width
                height: nowPlaying.height + 24
                radius: 8
                color: Theme.stripA
                Column {
                    id: nowPlaying
                    anchors { left: parent.left; right: parent.right; top: parent.top; margins: 12 }
                    spacing: 4
                    Text {
                        objectName: "playerTitle"
                        width: parent.width
                        elide: Text.ElideRight
                        color: songTitle.value ? Theme.text : Theme.subText
                        font.pixelSize: 24
                        font.bold: songTitle.value !== ""
                        text: songTitle.value ? songTitle.value : page.queue.length > 0 ? "停止中" : "曲がありません"
                    }
                    Text {
                        width: parent.width
                        elide: Text.ElideRight
                        visible: text !== ""
                        color: Theme.subText
                        font.pixelSize: 15
                        text: artist_.value || ""
                    }
                    Text {
                        width: parent.width
                        wrapMode: Text.Wrap
                        color: state_.value === "error" || state_.value === "waiting" ? Theme.warn : Theme.subText
                        font.pixelSize: 13
                        text: [Media.playerStateText(state_.value),
                               index_.value > 0 ? index_.value + " / " + page.queue.length + " 曲目" : ""].filter(s => s).join(" · ")
                              + (error_.value && (state_.value === "error" || state_.value === "waiting") ? "\n" + error_.value : "")
                    }

                    // position: tap or drag, the song moves there on release
                    Item {
                        id: seek
                        objectName: "playerSeek"
                        width: parent.width
                        height: 44
                        readonly property bool dragging: seekDrag.active
                        property real dragFraction: 0
                        readonly property real fraction: dragging ? dragFraction
                            : duration_.value > 0 ? Math.min(1, position_.value / duration_.value) : 0
                        function fractionAt(x) { return Math.max(0, Math.min(1, (x - bar.x) / bar.width)) }
                        Rectangle {
                            id: bar
                            anchors { left: parent.left; right: parent.right; verticalCenter: parent.verticalCenter; leftMargin: 10; rightMargin: 10 }
                            height: 8
                            radius: 4
                            color: Theme.control
                            Rectangle {
                                width: parent.width * seek.fraction
                                height: parent.height
                                radius: 4
                                color: seek.dragging ? Theme.warn : Theme.accent
                            }
                            Rectangle {
                                visible: duration_.value > 0
                                x: parent.width * seek.fraction - width / 2
                                anchors.verticalCenter: parent.verticalCenter
                                width: 20; height: 20; radius: 10
                                color: seek.dragging ? Theme.warn : "#d0d4da"
                            }
                        }
                        TapHandler {
                            enabled: duration_.value > 0
                            onTapped: (ev) => page.call("seek", { ms: Math.round(seek.fractionAt(ev.position.x) * duration_.value) })
                        }
                        DragHandler {
                            id: seekDrag
                            enabled: duration_.value > 0
                            target: null
                            yAxis.enabled: false
                            onCentroidChanged: if (active) seek.dragFraction = seek.fractionAt(centroid.position.x)
                            onActiveChanged: {
                                if (active) seek.dragFraction = seek.fractionAt(centroid.pressPosition.x)
                                else page.call("seek", { ms: Math.round(seek.dragFraction * duration_.value) })
                            }
                        }
                    }
                    Item {
                        width: parent.width
                        height: 16
                        Text {
                            anchors.left: parent.left
                            color: Theme.subText
                            font.pixelSize: 13
                            text: Media.timeText(seek.dragging ? seek.dragFraction * duration_.value : position_.value)
                        }
                        Text {
                            anchors.right: parent.right
                            color: Theme.subText
                            font.pixelSize: 13
                            text: duration_.value > 0 ? Media.timeText(duration_.value) : "--:--"
                        }
                    }
                }
            }

            // transport
            Row {
                spacing: 8
                readonly property real small: (controls.width - 3 * 8) * 0.2
                readonly property real big: controls.width - 3 * 8 - 3 * small
                MenuButton { objectName: "playerPrev"; width: parent.small; height: 64; fontSize: 20; label: "⏮"; onTapped: page.call("prev") }
                MenuButton {
                    objectName: "playerPlay"
                    width: parent.big; height: 64; fontSize: 20
                    label: page.playing ? "⏸ 一時停止" : "▶ 再生"
                    active: page.queue.length > 0
                    onTapped: page.call(page.playing ? "pause" : "play")
                }
                MenuButton { objectName: "playerStop"; width: parent.small; height: 64; fontSize: 20; label: "⏹"; onTapped: page.call("stop") }
                MenuButton { objectName: "playerNext"; width: parent.small; height: 64; fontSize: 20; label: "⏭"; onTapped: page.call("next") }
            }
            SettingRow {
                label: "リピート"
                controlWidth: Math.min(300, controls.width * 0.62)
                ParamSegments { path: page.base + "/repeat"; labels: ({ off: "なし", one: "1 曲", all: "全曲" }) }
            }
            SettingRow {
                label: "シャッフル"
                controlWidth: 100
                ParamSwitch { path: page.base + "/shuffle" }
            }

            // the mixer tracks this player plays into: volume, mute, level
            SettingSection { text: "ミキサーのトラック" }
            Column {
                id: trackList
                width: parent.width
                spacing: 6
                property int shown: 0
                Repeater {
                    id: trackRepeater
                    model: tracks
                    delegate: Rectangle {
                        id: strip
                        required property int index
                        required property int trackId
                        required property string name
                        required property string inputText
                        required property real fader
                        required property real volumeDb
                        required property bool mute
                        required property real levelL
                        required property real levelR
                        Param { id: kind; path: "/track/" + strip.trackId + "/input/kind" }
                        Param { id: source; path: "/track/" + strip.trackId + "/input/source" }
                        readonly property bool mine: kind.value === "player" && String(source.value) === String(page.player)
                        // trackList.shown counts the visible ones (for the "no track" hint)
                        property bool counted: false
                        function sync() { if (mine !== counted) { trackList.shown += mine ? 1 : -1; counted = mine } }
                        onMineChanged: sync()
                        Component.onCompleted: sync()
                        Component.onDestruction: if (counted) trackList.shown -= 1
                        objectName: mine ? "playerTrack_" + trackId : ""
                        visible: mine
                        width: trackList.width
                        height: mine ? 76 : 0
                        radius: Theme.radius
                        color: Theme.stripA
                        Text {
                            anchors { left: parent.left; top: parent.top; leftMargin: 10; topMargin: 6; right: muteButton.left }
                            elide: Text.ElideRight
                            color: Theme.text
                            font.pixelSize: 14
                            text: (strip.name || strip.inputText) + "  " + tracks.dbText(strip.volumeDb) + " dB"
                        }
                        // horizontal fader: moves relative to where the finger went down, double tap = 0 dB
                        Item {
                            id: hfader
                            anchors { left: parent.left; right: muteButton.left; bottom: parent.bottom; leftMargin: 10; rightMargin: 12; bottomMargin: 4 }
                            height: 40
                            property real startFader: 0
                            Rectangle {
                                id: groove
                                anchors { left: parent.left; right: parent.right; verticalCenter: parent.verticalCenter; leftMargin: 14; rightMargin: 14 }
                                height: 6
                                radius: 3
                                color: Theme.control
                                Rectangle { // level
                                    width: parent.width * Math.max(strip.levelL, strip.levelR)
                                    height: parent.height
                                    radius: 3
                                    color: Theme.ok
                                    opacity: 0.7
                                }
                            }
                            Rectangle {
                                x: groove.x + strip.fader * groove.width - width / 2
                                anchors.verticalCenter: parent.verticalCenter
                                width: 28; height: 34; radius: 5
                                color: faderDrag.active ? "#4fc3f7" : "#d0d4da"
                                Rectangle { anchors.centerIn: parent; width: 2; height: parent.height * 0.7; color: "#555" }
                            }
                            DragHandler {
                                id: faderDrag
                                target: null
                                yAxis.enabled: false
                                onActiveChanged: if (active) hfader.startFader = strip.fader
                                onTranslationChanged: if (active) tracks.setFader(strip.index, Math.max(0, Math.min(1, hfader.startFader + translation.x / groove.width)))
                            }
                            TapHandler { onDoubleTapped: tracks.setVolumeDb(strip.index, 0) }
                        }
                        ToggleButton {
                            id: muteButton
                            anchors { right: parent.right; rightMargin: 8; verticalCenter: parent.verticalCenter }
                            width: 64
                            fontSize: 14
                            label: "M"
                            on: strip.mute
                            onColor: Theme.mute
                            onTapped: tracks.toggleMute(strip.index)
                        }
                    }
                }
                Text {
                    width: parent.width
                    visible: trackList.shown <= 0
                    wrapMode: Text.Wrap
                    color: Theme.warn
                    font.pixelSize: 13
                    text: "このプレーヤーを入力にしたトラックがないので、音が出ません。"
                }
                MenuButton {
                    objectName: "playerAddTrack"
                    visible: trackList.shown <= 0
                    width: parent.width
                    height: Theme.touch
                    fontSize: 15
                    label: "プレーヤー " + page.player + " のトラックをミキサーに作る"
                    onTapped: page.addTrack()
                }
            }
            Item { width: 1; height: 4 }
        }
    }

    // --- right (below on narrow screens): the queue ---
    Item {
        id: queuePane
        anchors {
            top: page.narrow ? controlsPane.bottom : tabs.bottom
            left: page.narrow ? parent.left : controlsPane.right
            right: parent.right; bottom: parent.bottom
            topMargin: 12; leftMargin: 12; rightMargin: 12; bottomMargin: 12
        }

        Item {
            id: queueHead
            anchors { top: parent.top; left: parent.left; right: parent.right }
            height: Theme.touch
            Text {
                anchors { left: parent.left; verticalCenter: parent.verticalCenter }
                color: Theme.text
                font.pixelSize: 16
                font.bold: true
                text: "キュー（" + page.queue.length + " 曲）"
            }
            Row {
                anchors { right: parent.right; verticalCenter: parent.verticalCenter }
                spacing: 6
                MenuButton {
                    objectName: "playerAddServer"
                    width: 150; height: Theme.touch; fontSize: 14
                    label: "＋ サーバから…"
                    onTapped: page.addFromServer()
                }
                MenuButton {
                    objectName: "playerAddPath"
                    width: 110; height: Theme.touch; fontSize: 14
                    label: "＋ パスで…"
                    onTapped: page.addPath()
                }
                MenuButton {
                    objectName: "playerClear"
                    width: 90; height: Theme.touch; fontSize: 14
                    active: page.queue.length > 0
                    label: "全部消す"
                    onTapped: page.call("clear")
                }
            }
        }
        Text {
            id: linkNote
            anchors { top: queueHead.bottom; left: parent.left; right: parent.right; topMargin: 4 }
            height: visible ? implicitHeight : 0
            visible: linkState.value !== "ok" && linkState.value !== "off"
            wrapMode: Text.Wrap
            color: Theme.warn
            font.pixelSize: 13
            text: "メディアサーバ: " + Media.stateText(linkState.value)
        }

        ListView {
            id: queueList
            objectName: "playerQueue"
            anchors { top: linkNote.bottom; left: parent.left; right: parent.right; bottom: parent.bottom; topMargin: 8 }
            clip: true
            spacing: 4
            boundsBehavior: Flickable.StopAtBounds
            model: page.queue
            // keep the song that plays in view
            readonly property int playingRow: index_.value - 1
            onPlayingRowChanged: if (playingRow >= 0 && playingRow < count) positionViewAtIndex(playingRow, ListView.Contain)
            delegate: Rectangle {
                required property var modelData
                required property int index
                readonly property bool current: index_.value === index + 1
                objectName: "queueEntry_" + index
                width: queueList.width
                height: 56
                radius: Theme.radius
                color: tap.pressed ? Theme.controlPressed : current ? Theme.accentDim : Theme.control
                border.width: current ? 1 : 0
                border.color: Theme.accent
                Text {
                    id: number
                    anchors { left: parent.left; leftMargin: 10; verticalCenter: parent.verticalCenter }
                    width: 34
                    horizontalAlignment: Text.AlignRight
                    color: current ? "white" : Theme.subText
                    font.pixelSize: 14
                    text: current && page.playing ? "▶" : (index + 1)
                }
                Column {
                    anchors { left: number.right; leftMargin: 12; right: removeButton.left; rightMargin: 8; verticalCenter: parent.verticalCenter }
                    Text {
                        width: parent.width
                        elide: Text.ElideRight
                        color: "white"
                        font.pixelSize: 15
                        font.bold: current
                        text: Media.songTitle(modelData)
                    }
                    Text {
                        width: parent.width
                        elide: Text.ElideMiddle
                        color: Theme.subText
                        font.pixelSize: 11
                        text: [modelData.artist || "", modelData.duration_ms ? Media.timeText(modelData.duration_ms) : "",
                               Media.isServer(modelData.location) ? "サーバ" : "PC"].filter(s => s).join(" · ")
                    }
                }
                Item {
                    anchors { left: parent.left; top: parent.top; bottom: parent.bottom; right: removeButton.left }
                    TapHandler { id: tap; onTapped: page.call("play", { index: index + 1 }) }
                }
                MenuButton {
                    id: removeButton
                    anchors { right: parent.right; rightMargin: 4; verticalCenter: parent.verticalCenter }
                    width: 52; height: 44; fontSize: 15
                    label: "✕"
                    onTapped: page.call("remove", { index: index + 1 })
                }
            }
        }
        Text {
            anchors.centerIn: queueList
            width: queueList.width - 40
            visible: page.queue.length === 0
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            color: Theme.subText
            font.pixelSize: 15
            text: linkState.value === "off"
                  ? "曲がありません。「パスで…」でエンジンの PC の曲を足せます。\nメディアサーバの曲を使うには、設定でメディアサーバをオンにしてください。"
                  : "曲がありません。「サーバから…」で曲を足してください。"
        }
    }
}
