pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic

Window {
    id: report
    title: "实时诊断 · BibiLabo"
    transientParent: null
    width: Math.min(700, Screen.width - 32)
    height: Math.min(790, Screen.height - 96)
    minimumWidth: 390
    minimumHeight: 360
    color: "#191e27"

    readonly property bool localA: session.identity === "A端"
    readonly property string localTitle: "本机 · " + session.identity
    readonly property string peerTitle: "对方 · " + (localA ? "B端" : "A端")
    readonly property int margin: width < 500 ? 12 : 22
    readonly property int valueWidth: Math.floor(table.width * 0.30)
    readonly property var local: visible ? session.localStats : ({})
    readonly property var peer: visible ? session.peerStats : ({})
    readonly property var relay: visible ? session.relayStats : ({})
    readonly property string hint: visible ? session.diagnosticHint : ""
    function ms(value) {
        return Number.isFinite(value) ? Math.round(value) + " ms" : "—"
    }

    readonly property string networkSummary: {
        const cpu = relay.relay_cpu_percent
        return "端到端 RTT " + ms(local.peerRttMs) + "　距对方上报 " + ms(local.peerStatsAgeMs)
             + "\n中转进程 CPU " + (Number.isFinite(cpu) ? cpu.toFixed(1) + "%" : "—")
             + "　距采样 " + ms(relay.relay_sample_age_ms) + "　间隔 " + ms(relay.relay_sample_interval_ms)
    }

    // A row is a heading or a label, metric and unit. Relay rows name both A and B keys.
    function network(lane, name) {
        const link = "link_" + lane + "_"
        const a = lane + "_a_", b = lane + "_b_"
        return [
            [name + " · 端侧与中转"],
            ["端侧往返延迟 (RTT)", link + "tcp_rtt_ms", "ms"],
            ["端侧 TCP 重传", link + "tcp_retrans_per_s", "次/s"],
            ["端侧上传", link + "tx_bytes_mbps", "Mbps"],
            ["端侧下载", link + "rx_bytes_mbps", "Mbps"],
            ["端侧发送积压", link + "tx_queue_bytes", "B"],
            ["端侧接收积压", link + "rx_queue_bytes", "B"],
            [name + " · 中转发往各端"],
            ["中转往返延迟 (RTT)", a + "rtt_ms", "ms", b + "rtt_ms"],
            ["中转 TCP 重传", a + "retrans_per_s", "次/s", b + "retrans_per_s"],
            ["转发缓冲积压", a + "forward_queue_bytes", "B", b + "forward_queue_bytes"],
            ["内核发送积压", a + "send_queue_bytes", "B", b + "send_queue_bytes"],
            ["中转转发速率", lane + "_forward_ba_mbps", "Mbps", lane + "_forward_ab_mbps"]
        ]
    }

    readonly property var pages: [
        { title: "系统声", rows: [
            ["发送 · 播放源与混音"],
            ["系统声开关", "systemAudioEnabled", "启用"],
            ["采集状态", "systemActive", "启用"],
            ["已监听播放流", "systemMonitors", "路"],
            ["其中静音或零音量", "systemMonitorsMuted", "路"],
            ["混音前峰值", "systemMonitorPeak", "%"],
            ["编码输入峰值", "systemPeak", "%"],
            ["编码输出", "systemOut_per_s", "包/s"],
            ["网络发包", "link_system_tx_frames_per_s", "包/s"],
            ["接收 · 解码与播放"],
            ["网络收包", "link_system_rx_frames_per_s", "包/s"],
            ["送入解码", "systemAudioIn_per_s", "包/s"],
            ["解码峰值", "systemAudioPeak", "%"],
            ["应用内音量", "systemAudioVolume", "%"],
            ["调音后峰值", "systemAudioSinkPeak", "%"],
            ["播放输出", "systemAudioSink_per_s", "块/s"],
            ["系统播放流静音", "systemAudioStreamMuted", "静音"],
            ["系统播放流音量", "systemAudioStreamVolume", "%"],
            ["管线 · 状态与吞吐"],
            ["采集错误", "systemError", "错误"],
            ["播放错误", "systemAudioError", "错误"],
            ["播放状态", "systemAudioPlaying", "启用"],
            ["混音前采集", "systemMonitorPcm_per_s", "块/s"],
            ["编码输入", "systemPcm_per_s", "块/s"],
            ["上传速率", "link_system_tx_bytes_mbps", "Mbps"],
            ["下载速率", "link_system_rx_bytes_mbps", "Mbps"],
            ["解码输出", "systemAudioDecoded_per_s", "块/s"],
            ["距上次活动 · 非端到端延迟"],
            ["混音前采集", "systemMonitorAgeMs", "ms"],
            ["编码输出", "systemOutAgeMs", "ms"],
            ["接收音频", "systemAudioInAgeMs", "ms"],
            ["播放输出", "systemAudioSinkAgeMs", "ms"]
        ], note: "先看发送端的编码输入峰值，再看另一端的收包、解码和调音后峰值。部分平台无播放流数据。" },
        { title: "视频", rows: [
            ["发送 · 屏幕采集与编码"],
            ["共享开关", "sharingEnabled", "启用"],
            ["采集分辨率", "video_capture", "px"],
            ["原始采集", "video_capture_frames_per_s", "帧/s"],
            ["编码输出", "video_encoded_frames_per_s", "帧/s"],
            ["视频模块发包", "video_tx_packets_per_s", "包/s"],
            ["网络发包", "link_video_tx_frames_per_s", "包/s"],
            ["发送码率", "video_tx_bytes_mbps", "Mbps"],
            ["接收 · 解码与显示"],
            ["网络收包", "link_video_rx_frames_per_s", "包/s"],
            ["视频模块收包", "video_rx_packets_per_s", "包/s"],
            ["接收码率", "video_rx_bytes_mbps", "Mbps"],
            ["解码输出", "video_decoded_frames_per_s", "帧/s"],
            ["实际绘制", "video_painted_frames_per_s", "帧/s"],
            ["解码分辨率", "video_decode", "px"],
            ["绘制源尺寸", "video_display_source", "px"],
            ["可用画布", "video_viewport", "px"],
            ["显示尺寸", "video_display", "px"],
            ["显示缩放", "video_scale_factor", "%"],
            ["积压与丢弃"],
            ["采集队列积压", "video_capture_backlog_frames", "帧"],
            ["编码后丢弃", "video_tx_dropped_packets_per_s", "包/s"],
            ["发送积压", "link_video_tx_queue_frames", "包"],
            ["发送队列丢弃", "link_video_tx_drops_per_s", "包/s"],
            ["接收积压", "link_video_rx_queue_frames", "包"],
            ["接收队列丢弃", "link_video_rx_drops_per_s", "包/s"],
            ["解码前溢出", "video_decoder_overflow_drops_per_s", "包/s"],
            ["解码后丢弃", "video_decode_queue_drops_per_s", "帧/s"],
            ["画质参数"],
            ["编码帧率上限", "video_encoder_target_fps", "帧/s"],
            ["量化值（越低越清晰）", "video_encoder_quantizer", ""],
            ["解码输出上限", "video_decode_max", "px"]
        ], note: "从发送方的采集、编码读到另一列的解码、绘制。未打开观看窗口时可能没有绘制；显示尺寸为逻辑像素。" },
        { title: "网络", rows: network("video", "视频").concat(network("audio", "音频总计（语音、系统声、控制）")),
          note: "启用 TUN 或代理后，端侧 RTT 可能只反映本地连接。判断公网链路请看中转 RTT，并结合重传和积压。" },
        { title: "麦克风", rows: [
            ["发送 · 语音采集与编码"],
            ["麦克风开关", "micEnabled", "启用"],
            ["采集状态", "micActive", "启用"],
            ["采集错误", "micError", "错误"],
            ["原始采集", "micPcm_per_s", "块/s"],
            ["采集峰值", "micPeak", "%"],
            ["编码输出", "micOut_per_s", "包/s"],
            ["网络发包", "link_voice_tx_frames_per_s", "包/s"],
            ["上传速率", "link_voice_tx_bytes_mbps", "Mbps"],
            ["接收 · 语音解码与播放"],
            ["下载速率", "link_voice_rx_bytes_mbps", "Mbps"],
            ["网络收包", "link_voice_rx_frames_per_s", "包/s"],
            ["送入解码", "voiceIn_per_s", "包/s"],
            ["解码输出", "voiceDecoded_per_s", "块/s"],
            ["解码峰值", "voicePeak", "%"],
            ["播放音量", "voiceVolume", "%"],
            ["播放输出", "voiceSink_per_s", "块/s"],
            ["调音后峰值", "voiceSinkPeak", "%"],
            ["播放状态", "voicePlaying", "启用"],
            ["播放错误", "voiceError", "错误"]
        ], note: "对着麦克风说话，先看本端采集峰值，再看另一端的收包和调音后峰值。提交播放不表示扬声器一定有声音。" }
    ]

    function value(row, here) {
        const data = row[3] ? relay : here ? local : peer
        const key = row[3] && here !== localA ? row[3] : row[1]
        const unit = row[2]
        if (unit === "px") {
            const w = data[key + "_width"], h = data[key + "_height"]
            return w > 0 && h > 0 ? w + " × " + h : "—"
        }
        const n = data[key]
        if (n === undefined) return "—"
        if (unit === "启用") return n ? "已开启" : "已关闭"
        if (unit === "错误") return n ? "有错误" : "无"
        if (unit === "静音") return n ? "已静音" : "未静音"
        if (!Number.isFinite(n)) return "—"
        if (!unit) return String(n)
        if (unit === "%") return (n * 100).toFixed(1) + "%"
        if (unit === "B" && n >= 1024) return (n / 1024).toFixed(1) + " KiB"
        return Number(n.toFixed(unit === "Mbps" ? 3 : 1)) + " " + unit
    }

    function copySnapshot() {
        const lines = [title, hint, networkSummary, "— 暂无数据", "环节\t" + localTitle + "\t" + peerTitle]
        for (const page of pages) {
            lines.push("\n" + page.title)
            for (const row of page.rows)
                lines.push(row.length === 1 ? row[0] : row[0] + "\t" + value(row, true) + "\t" + value(row, false))
        }
        snapshot.text = lines.join("\n")
        snapshot.selectAll()
        snapshot.copy()
        copied.restart()
    }
    TextEdit { id: snapshot; visible: false; textFormat: TextEdit.PlainText }
    Timer { id: copied; interval: 1800 }

    component LabelText: Text {
        color: "#e8eef7"
        font.family: "Noto Sans CJK SC"
        font.pixelSize: 14
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
    }

    component Reading: LabelText {
        required property var row
        property bool here: false
        anchors.right: parent.right
        anchors.rightMargin: here ? report.valueWidth : 0
        anchors.verticalCenter: parent.verticalCenter
        width: report.valueWidth - 3
        horizontalAlignment: Text.AlignRight
        text: row.length === 1 ? "" : report.value(row, here)
        color: text === "有错误" || text === "已静音" ? "#ff9c91" : text === "—" ? "#aeb9c9" : "#e8eef7"
    }

    Column {
        id: header
        x: report.margin
        y: 14
        width: parent.width - 2 * x
        spacing: 10
        Item {
            width: parent.width
            height: 36
            LabelText {
                id: heading
                text: "实时诊断"
                font.pixelSize: 21
                font.weight: Font.DemiBold
                anchors.verticalCenter: parent.verticalCenter
            }
            LabelText {
                anchors.left: heading.right
                anchors.leftMargin: 12
                anchors.verticalCenter: parent.verticalCenter
                font.pixelSize: 12
                color: "#aeb9c9"
                text: "每秒更新，— 表示无数据"
            }
            KeyButton {
                anchors.right: parent.right
                symbol: Glyph.Copy
                text: copied.running ? "已复制" : "复制全部"
                onClicked: report.copySnapshot()
            }
        }
        ScrollView {
            id: guidance
            width: parent.width
            height: Math.min(84, evidence.implicitHeight)
            visible: report.hint.length > 0
            contentWidth: availableWidth
            ScrollBar.vertical.policy: evidence.implicitHeight > height ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff
            clip: true
            LabelText {
                id: evidence
                width: guidance.availableWidth - 10
                color: "#ffcc9f"
                text: report.hint
            }
        }
        TabBar {
            id: tabs
            width: parent.width
            background: Rectangle { radius: 9; color: "#252c37" }
            onCurrentIndexChanged: view.contentY = 0
            Repeater {
                model: report.pages
                TabButton {
                    id: tab
                    required property var modelData
                    text: modelData.title
                    height: 36
                    contentItem: LabelText {
                        text: tab.text
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                        color: tab.checked ? "#122029" : "#d6deeb"
                        font.weight: Font.Medium
                    }
                    background: Rectangle {
                        color: tab.checked ? "#84efcb" : tab.hovered ? "#3c4554" : "transparent"
                        radius: 8
                        border.width: tab.visualFocus ? 2 : 0
                        border.color: "white"
                    }
                }
            }
        }
        LabelText {
            width: parent.width
            visible: report.height >= 440
            text: report.pages[tabs.currentIndex].note
            color: "#aeb9c9"
            font.pixelSize: 13
        }
        LabelText {
            width: parent.width
            visible: tabs.currentIndex === 2
            text: report.networkSummary
            font.pixelSize: 13
        }
        Item {
            width: table.width
            height: 24
            LabelText { text: "环节"; color: "#aeb9c9" }
            LabelText { anchors.right: parent.right; anchors.rightMargin: report.valueWidth; text: report.localTitle; color: "#84efcb" }
            LabelText { anchors.right: parent.right; text: report.peerTitle; color: "#b2bdff" }
        }
    }

    Flickable {
        id: view
        anchors.top: header.bottom
        anchors.topMargin: 4
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 12
        x: report.margin
        width: parent.width - x
        contentWidth: width
        contentHeight: table.height
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AlwaysOn }
        clip: true
        Column {
            id: table
            width: header.width
            Repeater {
                model: report.visible ? report.pages[tabs.currentIndex].rows : []
                delegate: Rectangle {
                    id: line
                    required property var modelData
                    readonly property bool section: modelData.length === 1
                    width: table.width
                    height: section ? 34 : Math.max(label.height, first.height, second.height) + 7
                    color: section ? "#2b3340" : "transparent"
                    radius: 5
                    LabelText {
                        id: label
                        anchors.verticalCenter: parent.verticalCenter
                        x: line.section ? 9 : 0
                        width: line.section ? parent.width - 18 : parent.width - 2 * report.valueWidth
                        text: line.modelData[0]
                        color: line.section ? "#f2f6fc" : "#bec8d7"
                        font.weight: line.section ? Font.Medium : Font.Normal
                    }
                    Reading { id: first; row: line.modelData; here: true }
                    Reading { id: second; row: line.modelData }
                }
            }
            LabelText {
                width: parent.width
                visible: tabs.currentIndex === 3 && text.length > 0
                color: "#aeb9c9"
                text: report.local.micDevice ? "本机录音设备（不复制）：" + report.local.micDevice
                                               + (report.local.micMuted ? " · 录音流已静音" : "") : ""
            }
        }
    }
}
