pragma Singleton
import QtQuick

// Words for the media server link and the BGM players (protocol.md 5.11, 5.12), and which files each
// place can use.
QtObject {
    // The player that the BGM page shows; openPlayer(n) shows that page on player n (Main.qml listens).
    property int currentPlayer: 1
    signal pageWanted(string key)
    function openPlayer(n) {
        if (n >= 1 && n <= 4) currentPlayer = n
        pageWanted("player")
    }

    readonly property var sampleExts: ["wav", "flac", "mp3", "ogg"]
    readonly property var songExts: ["wav", "flac", "mp3", "ogg", "m4a", "aac", "wma", "mp4"]
    readonly property var videoExts: ["mp4", "m4v", "mov", "mkv", "avi", "wmv", "webm", "ts", "mts", "m2ts"]
    readonly property var imageExts: ["png", "jpg", "jpeg", "bmp", "gif", "tif", "tiff", "webp"]

    function extOf(name) {
        const s = String(name || "")
        const dot = s.lastIndexOf(".")
        return dot < 0 ? "" : s.substring(dot + 1).toLowerCase()
    }
    function accepts(exts, name) { return exts.indexOf(extOf(name)) >= 0 }
    function isServer(location) { return String(location || "").indexOf("server:") === 0 }
    // "server:music/アルバム/01.mp3" or "C:\\x\\01.mp3" -> "01.mp3"
    function fileName(location) {
        const s = String(location || "")
        return s.split(/[\\/]/).pop()
    }
    // How a file setting reads: "サーバ: アルバム/01.mp3" or the path itself.
    function locationText(location) {
        const s = String(location || "")
        if (!isServer(s)) return s
        const rest = s.substring(7)
        const slash = rest.indexOf("/")
        return "サーバ（" + rootLabel(rest.substring(0, slash)) + "）: " + rest.substring(slash + 1)
    }
    function rootLabel(root) {
        return root === "music" ? "音楽" : root === "video" ? "動画" : root === "photo" ? "写真" : root === "files" ? "ファイル" : root
    }
    function stateText(s) {
        return s === "ok" ? "使えます" : s === "off" ? "使わない" : s === "unreachable" ? "メディアクライアントが見つかりません"
             : s === "signed_out" ? "メディアクライアントがログインしていません" : s === "error" ? "エラー" : String(s || "")
    }
    function stateColor(s) {
        return s === "ok" ? Theme.ok : s === "off" ? Theme.subText : Theme.warn
    }
    function playerStateText(s) {
        return s === "playing" ? "再生中" : s === "paused" ? "一時停止" : s === "buffering" ? "読み込み中…"
             : s === "waiting" ? "メディアクライアント待ち" : s === "error" ? "エラー" : "停止"
    }
    function timeText(ms) {
        const t = Math.max(0, Math.floor(Number(ms || 0) / 1000))
        const m = Math.floor(t / 60), s = t % 60
        return m + ":" + (s < 10 ? "0" : "") + s
    }
    function queueOf(json) {
        try {
            const q = JSON.parse(String(json || "[]"))
            return Array.isArray(q) ? q : []
        } catch (e) {
            return []
        }
    }
    function songTitle(item) {
        return item.title ? item.title : fileName(item.location).replace(/\.[^.]*$/, "")
    }
}
