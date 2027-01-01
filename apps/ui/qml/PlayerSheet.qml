import QtQuick
import DcUi.Params

// One BGM player (protocol.md 5.12): what plays, the controls, repeat / shuffle and the queue. Songs
// are added from the media client's server or as a path on the engine's PC.
Sheet {
    id: root
    property int player: 0
    readonly property string base: player > 0 ? "/player/" + player : ""
    readonly property var queue: Media.queueOf(queue_.value)

    function open(n) {
        player = n
        title = "BGM プレーヤー " + n
        shown = true
    }
    function call(method, args) {
        params.call(root.base + "/" + method, args || {}, (ok, v) => { if (!ok) Sheets.toast.show(String(v)) })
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
            if (p !== "") root.call("enqueue", { items: p })
        })
    }

    panelWidth: 620
    onClosed: player = 0

    Param { id: queue_; path: root.base ? root.base + "/queue" : "" }
    Param { id: state_; path: root.base ? root.base + "/state" : "" }
    Param { id: index_; path: root.base ? root.base + "/index" : "" }
    Param { id: position_; path: root.base ? root.base + "/position_ms" : "" }
    Param { id: duration_; path: root.base ? root.base + "/duration_ms" : "" }
    Param { id: songTitle; path: root.base ? root.base + "/title" : "" }
    Param { id: artist_; path: root.base ? root.base + "/artist" : "" }
    Param { id: error_; path: root.base ? root.base + "/error" : "" }
    Param { id: linkState; path: "/media_server/state" }

    // now playing
    Column {
        width: parent ? parent.width : 0
        spacing: 2
        Text {
            width: parent.width
            elide: Text.ElideRight
            color: Theme.text
            font.pixelSize: 18
            text: songTitle.value ? songTitle.value : "（曲なし）"
        }
        Text {
            width: parent.width
            elide: Text.ElideRight
            color: state_.value === "error" || state_.value === "waiting" ? Theme.warn : Theme.subText
            font.pixelSize: 13
            text: [Media.playerStateText(state_.value), artist_.value || "",
                   index_.value > 0 ? index_.value + " / " + root.queue.length + " 曲目" : ""].filter(s => s).join(" · ")
                  + (error_.value && (state_.value === "error" || state_.value === "waiting") ? "\n" + error_.value : "")
            wrapMode: Text.Wrap
        }
    }
    // position; a tap moves there
    Item {
        width: parent ? parent.width : 0
        height: 36
        Rectangle {
            id: bar
            anchors { left: parent.left; right: timeLabel.left; rightMargin: 10; verticalCenter: parent.verticalCenter }
            height: 8
            radius: 4
            color: Theme.control
            Rectangle {
                width: duration_.value > 0 ? parent.width * Math.min(1, position_.value / duration_.value) : 0
                height: parent.height
                radius: 4
                color: Theme.accent
            }
        }
        TapHandler {
            enabled: duration_.value > 0
            onTapped: (ev) => root.call("seek", { ms: Math.round(Math.max(0, Math.min(1, ev.position.x / bar.width)) * duration_.value) })
        }
        Text {
            id: timeLabel
            anchors { right: parent.right; verticalCenter: parent.verticalCenter }
            color: Theme.subText
            font.pixelSize: 13
            text: Media.timeText(position_.value) + " / " + (duration_.value > 0 ? Media.timeText(duration_.value) : "--:--")
        }
    }
    Row {
        spacing: 8
        readonly property real buttonWidth: (root.contentWidth - 3 * 8) / 4
        MenuButton { objectName: "playerPrev"; width: parent.buttonWidth; label: "⏮ 前"; onTapped: root.call("prev") }
        MenuButton {
            objectName: "playerPlay"
            width: parent.buttonWidth
            label: state_.value === "playing" || state_.value === "buffering" ? "⏸ 一時停止" : "▶ 再生"
            active: root.queue.length > 0
            onTapped: root.call(state_.value === "playing" || state_.value === "buffering" ? "pause" : "play")
        }
        MenuButton { objectName: "playerStop"; width: parent.buttonWidth; label: "⏹ 停止"; onTapped: root.call("stop") }
        MenuButton { objectName: "playerNext"; width: parent.buttonWidth; label: "次 ⏭"; onTapped: root.call("next") }
    }
    SettingRow {
        label: "リピート"
        controlWidth: 300
        ParamSegments { path: root.base ? root.base + "/repeat" : ""; labels: ({ off: "なし", one: "1 曲", all: "全曲" }) }
    }
    SettingRow {
        label: "シャッフル"
        controlWidth: 100
        ParamSwitch { path: root.base ? root.base + "/shuffle" : "" }
    }

    SettingSection { text: "キュー（" + root.queue.length + " 曲）" }
    Text {
        width: parent ? parent.width : 0
        visible: linkState.value !== "ok" && linkState.value !== "off"
        wrapMode: Text.Wrap
        color: Theme.warn
        font.pixelSize: 13
        text: "メディアサーバ: " + Media.stateText(linkState.value)
    }
    Row {
        spacing: 8
        MenuButton {
            objectName: "playerAddServer"
            width: (root.contentWidth - 8) * 0.6
            height: Theme.touch
            fontSize: 15
            label: "サーバから追加…"
            onTapped: root.addFromServer()
        }
        MenuButton {
            objectName: "playerAddPath"
            width: (root.contentWidth - 8) * 0.4
            height: Theme.touch
            fontSize: 15
            label: "パスで追加…"
            onTapped: root.addPath()
        }
    }
    Repeater {
        model: root.queue
        delegate: Rectangle {
            required property var modelData
            required property int index
            readonly property bool current: index_.value === index + 1
            objectName: "queueEntry_" + index
            width: parent ? parent.width : 0
            height: 52
            radius: Theme.radius
            color: tap.pressed ? Theme.controlPressed : Theme.control
            border.width: current ? 2 : 0
            border.color: Theme.accent
            Column {
                anchors { left: parent.left; leftMargin: 12; right: removeButton.left; rightMargin: 8; verticalCenter: parent.verticalCenter }
                Text {
                    width: parent.width
                    elide: Text.ElideRight
                    color: "white"
                    font.pixelSize: 15
                    text: (index + 1) + ". " + Media.songTitle(modelData)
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
                TapHandler { id: tap; onTapped: root.call("play", { index: index + 1 }) }
            }
            MenuButton {
                id: removeButton
                anchors { right: parent.right; rightMargin: 4; verticalCenter: parent.verticalCenter }
                width: 52; height: 44; fontSize: 15
                label: "✕"
                onTapped: root.call("remove", { index: index + 1 })
            }
        }
    }
    MenuButton {
        objectName: "playerClear"
        width: parent ? parent.width : 0
        visible: root.queue.length > 0
        label: "キューを空にする"
        onTapped: root.call("clear")
    }
}
