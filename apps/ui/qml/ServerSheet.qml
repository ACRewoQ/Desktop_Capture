import QtQuick
import DcUi.Params

// Picks files from the media client's server (/media_server/list, /search, /thumb; the engine relays
// them): open({ title, roots: ["music", ...], exts: Media.songExts, many: false, folderLabel }, callback).
// callback(items) gets [{ location, title, artist, duration_ms }]. With many, a tap adds one file and
// the sheet stays open; "このフォルダーをすべて" adds every usable file of the folder.
Sheet {
    id: root
    property var roots: ["music"]
    property var exts: []
    property bool many: false
    property var callback: null
    property string root_: "music"
    property string dir: ""
    property string query: "" // non-empty: showing search results
    property var entries: []
    property int total: 0
    property int nextOffset: 0 // of the folder's unfiltered list
    property bool loading: false
    property string message: ""
    property var thumbs: ({})  // location -> data URL
    property var thumbQueue: []
    property bool thumbBusy: false
    property var places: ({})  // root -> last folder, kept between openings
    readonly property int pageSize: 200

    function open(opts, cb) {
        title = opts.title || "サーバから選ぶ"
        roots = opts.roots || ["music"]
        exts = opts.exts || []
        many = !!opts.many
        callback = cb || null
        if (roots.indexOf(root_) < 0) root_ = roots[0]
        dir = places[root_] || ""
        query = ""
        shown = true
        reload()
    }
    function reload() {
        if (query) search(query)
        else load(dir, 0)
    }
    function usable(e) { return !e.folder && (exts.length === 0 || Media.accepts(exts, e.name)) }
    function errorText(v) {
        const s = String(v)
        if (s.indexOf("link is off") >= 0) return "メディアサーバを使う設定がオフです（設定ページの「メディアサーバ」）"
        if (s.indexOf("not reachable") >= 0) return "メディアクライアントが見つかりません。同じ PC で起動して「連携」をオンにしてください"
        if (s.indexOf("not signed in") >= 0) return "メディアクライアントがログインしていません"
        if (s.indexOf("not found") >= 0) return "見つかりません"
        if (s.indexOf("permission") >= 0) return "このフォルダーを見る権限がありません"
        return s
    }
    function load(d, offset) {
        if (offset === 0) { entries = []; total = 0 }
        message = ""
        loading = true
        const asked = d, askedRoot = root_
        params.call("/media_server/list", { root: root_, path: d, offset: offset, count: pageSize }, (ok, v) => {
            if (askedRoot !== root.root_ || root.query) return
            loading = false
            if (!ok) {
                if (asked !== "" && String(v).indexOf("not found") >= 0) { load("", 0); return }
                message = errorText(v)
                return
            }
            const r = JSON.parse(v)
            dir = r.path
            places[root_] = dir
            const list = r.items.filter(e => e.folder || usable(e))
            entries = offset === 0 ? list : entries.concat(list)
            total = r.total
            nextOffset = r.offset + r.items.length
            if (entries.length === 0 && total === 0) message = "このフォルダーは空です"
            else if (entries.length === 0) message = "このフォルダーには使えるファイルがありません"
            queueThumbs(list)
        })
    }
    function search(q) {
        query = q
        entries = []
        total = 0
        message = ""
        loading = true
        params.call("/media_server/search", { q: q, root: root_, limit: pageSize }, (ok, v) => {
            if (root.query !== q) return
            loading = false
            if (!ok) { message = errorText(v); return }
            const list = JSON.parse(v).items.filter(e => e.folder || usable(e))
            entries = list
            total = list.length
            if (list.length === 0) message = "「" + q + "」は見つかりませんでした"
            queueThumbs(list)
        })
    }
    function enter(path) { query = ""; load(path, 0) }
    function up() { enter(dir.indexOf("/") < 0 ? "" : dir.substring(0, dir.lastIndexOf("/"))) }
    function switchRoot(r) {
        if (r === root_) return
        places[root_] = dir
        root_ = r
        query = ""
        dir = places[r] || ""
        load(dir, 0)
    }
    // Thumbnails one at a time (pictures and videos only; a remote controller has little memory).
    function queueThumbs(list) {
        if (root_ !== "photo" && root_ !== "video" && root_ !== "files") return
        const q = thumbQueue.slice()
        for (const e of list)
            if (e.thumb && !e.folder && thumbs[e.location] === undefined) q.push(e)
        thumbQueue = q
        nextThumb()
    }
    function nextThumb() {
        if (thumbBusy || thumbQueue.length === 0 || !shown) return
        const e = thumbQueue[0]
        thumbQueue = thumbQueue.slice(1)
        thumbBusy = true
        params.call("/media_server/thumb", { root: e.root, path: e.path }, (ok, v) => {
            thumbBusy = false
            const t = Object.assign({}, thumbs)
            t[e.location] = ok ? "data:image/jpeg;base64," + v : ""
            thumbs = t
            nextThumb()
        })
    }
    function itemOf(e) {
        return { location: e.location, title: e.title || "", artist: e.artist || "", duration_ms: e.duration_ms || 0 }
    }
    function pick(e) {
        if (callback) callback([itemOf(e)])
        if (many) Sheets.toast.show("「" + (e.title || e.name) + "」を追加しました")
        else close()
    }
    function pickAll() {
        const list = entries.filter(e => usable(e)).map(e => itemOf(e))
        if (list.length === 0) return
        if (callback) callback(list)
        Sheets.toast.show(list.length + " 曲を追加しました")
    }
    function sizeText(bytes) {
        const mb = Number(bytes || 0) / 1048576
        return mb >= 1 ? mb.toFixed(1) + " MB" : Math.max(1, Math.round(Number(bytes || 0) / 1024)) + " KB"
    }

    panelWidth: 640
    onClosed: { callback = null; thumbQueue = []; thumbs = ({}) }

    Param { id: linkState; path: "/media_server/state" }

    Text {
        width: parent ? parent.width : 0
        visible: linkState.value !== "ok"
        wrapMode: Text.Wrap
        color: Theme.warn
        font.pixelSize: 14
        text: "連携の状態: " + Media.stateText(linkState.value)
    }

    SegmentTabs {
        visible: root.roots.length > 1
        model: root.roots.map(r => ({ key: r, label: Media.rootLabel(r) }))
        current: root.root_
        onSelected: (key) => root.switchRoot(key)
    }

    Item {
        width: parent ? parent.width : 0
        height: Theme.touch
        MenuButton {
            id: upButton
            objectName: "serverUp"
            anchors { left: parent.left; verticalCenter: parent.verticalCenter }
            width: 88; height: Theme.touch; fontSize: 14
            label: root.query ? "← 戻る" : "↑ 上へ"
            active: root.query !== "" || root.dir !== ""
            onTapped: root.query ? root.enter(root.dir) : root.up()
        }
        Text {
            anchors { left: upButton.right; leftMargin: 10; right: searchButton.left; rightMargin: 8; verticalCenter: parent.verticalCenter }
            elide: Text.ElideLeft
            color: Theme.subText
            font.pixelSize: 14
            text: root.query ? "「" + root.query + "」の検索結果"
                : "/ " + Media.rootLabel(root.root_) + (root.dir === "" ? "" : " / " + root.dir.split("/").join(" / "))
        }
        MenuButton {
            id: searchButton
            objectName: "serverSearch"
            anchors { right: parent.right; verticalCenter: parent.verticalCenter }
            width: 96; height: Theme.touch; fontSize: 14
            label: "検索…"
            onTapped: Sheets.text.open("名前・タグで探す", root.query, t => { if (String(t).trim() !== "") root.search(String(t).trim()) })
        }
    }

    MenuButton {
        objectName: "serverAddAll"
        width: parent ? parent.width : 0
        height: Theme.touch
        fontSize: 15
        visible: root.many && !root.loading && root.entries.some(e => root.usable(e))
        label: root.query ? "検索結果をすべて追加" : "このフォルダーの曲をすべて追加"
        onTapped: root.pickAll()
    }

    Text {
        width: parent ? parent.width : 0
        visible: root.message !== "" || root.loading
        wrapMode: Text.Wrap
        color: root.loading ? Theme.subText : Theme.warn
        font.pixelSize: 14
        text: root.loading ? "読み込み中…" : root.message
    }

    Repeater {
        model: root.entries
        delegate: Rectangle {
            required property var modelData
            required property int index
            readonly property string thumb: root.thumbs[modelData.location] || ""
            objectName: "serverEntry_" + index
            width: parent ? parent.width : 0
            height: thumb ? 72 : modelData.artist || modelData.duration_ms ? 56 : 48
            radius: Theme.radius
            color: tap.pressed ? Theme.controlPressed : modelData.folder ? Theme.stripB : Theme.control
            Image {
                id: pic
                visible: parent.thumb !== ""
                anchors { left: parent.left; leftMargin: 6; verticalCenter: parent.verticalCenter }
                width: visible ? 96 : 0
                height: 60
                fillMode: Image.PreserveAspectFit
                asynchronous: true
                sourceSize.width: 192
                source: parent.thumb
            }
            Column {
                anchors { left: pic.right; leftMargin: pic.visible ? 10 : 12; right: detail.left; rightMargin: 8; verticalCenter: parent.verticalCenter }
                Text {
                    width: parent.width
                    elide: Text.ElideMiddle
                    color: modelData.folder ? Theme.accent : "white"
                    font.pixelSize: 15
                    text: modelData.folder ? modelData.name : (modelData.title || modelData.name)
                }
                Text {
                    width: parent.width
                    visible: !modelData.folder && (!!modelData.artist || !!modelData.title || root.query !== "")
                    elide: Text.ElideRight
                    color: Theme.subText
                    font.pixelSize: 11
                    text: [modelData.artist || "", modelData.title ? modelData.name : "", root.query ? modelData.path : ""].filter(s => s).join(" · ")
                }
            }
            Text {
                id: detail
                anchors { right: parent.right; rightMargin: 12; verticalCenter: parent.verticalCenter }
                color: Theme.subText
                font.pixelSize: 12
                text: modelData.folder ? "›" : modelData.duration_ms ? Media.timeText(modelData.duration_ms) : root.sizeText(modelData.size)
            }
            TapHandler {
                id: tap
                onTapped: modelData.folder ? root.enter(modelData.path) : root.pick(modelData)
            }
        }
    }

    MenuButton {
        objectName: "serverMore"
        width: parent ? parent.width : 0
        visible: !root.loading && root.query === "" && root.nextOffset < root.total
        label: "続きを表示（残り " + (root.total - root.nextOffset) + " 件）"
        onTapped: root.load(root.dir, root.nextOffset)
    }
}
