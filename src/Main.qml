import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import QtQuick.Shapes
import QtMultimedia

ApplicationWindow {
    id: win
    width: 960; height: 700
    minimumWidth: 720; minimumHeight: 460
    visible: true
    title: "monologue"
    // The chrome follows the Omarchy theme's light or dark mode; the camera picture and what sits on it stay dark.
    color: win.light ? "#f4f4f5" : "#0e0e10"
    Material.theme: win.light ? Material.Light : Material.Dark
    readonly property bool light: theme.light
    Material.accent: theme.accent
    readonly property color accent: theme.accent
    readonly property color accentForeground: theme.foreground
    readonly property int cornerRadius: theme.radius
    // Right-to-left languages mirror the window; the Translator sets the application's layout direction.
    // Popups don't inherit it, so each dialog's content and buttons opt in too.
    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    readonly property bool finished: backend.state === "finished" || backend.state === "saving"
    readonly property bool busy: backend.state === "finalizing" || backend.state === "saving"
    readonly property bool overlayOpen: closeDialog.visible || unsavedDialog.visible || restartDialog.visible || overwriteDialog.visible || helpDialog.visible || backend.dialogOpen
    property bool quitting: false
    property var playbackOutput: null
    function time(seconds) {
        var s = Math.max(0, Math.floor(seconds))
        return (s >= 3600 ? Math.floor(s/3600) + ":" : "") + String(Math.floor(s/60)%60).padStart(2,"0") + ":" + String(s%60).padStart(2,"0")
    }
    function preciseTime(seconds) {
        var cs = Math.round(Math.max(0, seconds) * 100)
        var m = Math.floor(cs / 6000), s = (cs - m * 6000) / 100
        return String(m).padStart(2, "0") + ":" + s.toFixed(2).padStart(5, "0")
    }
    // Where playback continues from t: t itself inside a clip, else the next
    // clip's start; -1 past the last clip.
    function playableFrom(t) {
        var clips = backend.clips
        for (var i = 0; i < clips.length; ++i)
            if (t < clips[i].end - 0.03) return Math.max(t, clips[i].start)
        return -1
    }
    function seekTo(t) {
        t = Math.max(0, Math.min(t, backend.duration))
        editBar.playheadSec = t
        player.position = Math.round(t * 1000)
    }
    function togglePlayback() {
        if (playbackOutput === null) playbackOutput = playbackAudio.createObject(win)
        if (player.playbackState === MediaPlayer.PlayingState) { player.pause(); return }
        var from = playableFrom(editBar.playheadSec)
        seekTo(from < 0 ? backend.clips[0].start : from)
        player.play()
    }
    // The gap before clip n; n equal to the clip count is the tail after the last clip.
    function gapAt(t) {
        var n = 0
        while (n < backend.clips.length && backend.clips[n].end <= t) ++n
        return n
    }
    function restoreGap(gap) {
        var clips = backend.clips
        if (gap === 0) backend.setClip(0, 0, clips[0].end)
        else if (gap === clips.length) backend.setClip(gap - 1, clips[gap - 1].start, backend.duration)
        else backend.joinClips(gap - 1)
    }
    function removeOrRestore() {
        var i = editBar.clipAt(editBar.playheadSec)
        if (i >= 0) backend.removeClip(i)
        else restoreGap(gapAt(editBar.playheadSec))
    }
    // Moves an edge of the clip under the playhead to it; in a gap, the neighbouring clip grows.
    function trimToPlayhead(start) {
        var t = editBar.playheadSec, clips = backend.clips
        var i = editBar.clipAt(t)
        if (i < 0) i = start ? gapAt(t) : gapAt(t) - 1
        if (i < 0 || i >= clips.length) return
        if (start) backend.setClip(i, t, clips[i].end)
        else backend.setClip(i, clips[i].start, t)
    }
    function jumpToPause(direction) {
        var marks = backend.pauses.slice()
        for (var c = 0; c < backend.clips.length; ++c) marks.push(backend.clips[c].start, backend.clips[c].end)
        marks.sort((a, b) => a - b)
        var t = editBar.playheadSec, target = direction > 0 ? marks[marks.length - 1] : marks[0]
        for (var i = 0; i < marks.length; ++i) {
            if (direction > 0 && marks[i] > t + 0.01) { target = marks[i]; break }
            if (direction < 0 && marks[i] < t - 0.01) target = marks[i]
        }
        player.pause(); seekTo(target)
    }
    function space() { if (finished) togglePlayback(); else backend.toggleRecording() }
    // Leaving the editor deletes the take, so ask first unless it's been saved as it stands.
    function leaveTake(action) {
        if (backend.unsaved) { player.pause(); unsavedDialog.action = action; unsavedDialog.open() }
        else leave(action)
    }
    function leave(action) {
        player.stop()
        if (action === "quit") { backend.closeTake(); quitting = true; win.close() }
        else { backend.newRecording(); liveVideo.forceActiveFocus() }
    }
    function closeSafely() {
        if (busy || backend.dialogOpen) return
        if (backend.takeActive) closeDialog.open()
        else if (finished) leaveTake("quit")
        else { quitting = true; win.close() }
    }
    onClosing: close => {
        if (!quitting && (backend.takeActive || busy || backend.dialogOpen || finished)) { close.accepted = false; closeSafely() }
    }
    Connections {
        target: backend
        function onSafeToClose() { win.quitting = true; win.close() }
        function onOverwriteRequested(path) { overwriteDialog.targetPath = path; overwriteDialog.open() }
        function onChanged() { if (!win.finished) player.stop() }
    }
    Component.onCompleted: backend.setPreview(liveVideo.videoSink)

    // Controls handle Space themselves. A window shortcut only takes it when
    // focus is on the preview/background; no double action from focused buttons.
    readonly property bool controlFocused: activeFocusItem && (activeFocusItem instanceof AbstractButton || activeFocusItem instanceof ComboBox || activeFocusItem instanceof Slider || activeFocusItem instanceof TextInput)
    Shortcut {
        sequence: "Space"; context: Qt.WindowShortcut; autoRepeat: false
        enabled: !win.overlayOpen && !cameraChoice.popup.visible && !microphoneChoice.popup.visible && !win.controlFocused && !win.busy
        onActivated: win.space()
    }
    // Stopping ends the take and opens it for editing.
    Shortcut { sequences: ["Ctrl+Return", "Ctrl+Enter"]; context: Qt.WindowShortcut; autoRepeat: false; enabled: backend.takeActive && !win.busy && !win.overlayOpen; onActivated: backend.finish() }
    Shortcut { sequences: ["Return", "Enter"]; context: Qt.WindowShortcut; autoRepeat: false; enabled: backend.takeActive && !win.busy && !win.overlayOpen && !win.controlFocused; onActivated: backend.finish() }
    Shortcut { sequence: "Ctrl+S"; context: Qt.WindowShortcut; autoRepeat: false; enabled: win.finished && !win.busy && !win.overlayOpen; onActivated: { player.pause(); backend.save() } }
    Shortcut {
        sequence: "Escape"; context: Qt.WindowShortcut; autoRepeat: false
        enabled: (backend.takeActive || win.finished) && !win.busy && !win.overlayOpen && !cameraChoice.popup.visible && !microphoneChoice.popup.visible
        onActivated: { player.pause(); restartDialog.open() }
    }
    // Editing the finished clip.
    readonly property bool editing: win.finished && !win.busy && !win.overlayOpen && !editBar.interacting
    Shortcut { sequence: "Left"; context: Qt.WindowShortcut; enabled: win.editing && !win.controlFocused; onActivated: win.seekTo(editBar.playheadSec - 1) }
    Shortcut { sequence: "Right"; context: Qt.WindowShortcut; enabled: win.editing && !win.controlFocused; onActivated: win.seekTo(editBar.playheadSec + 1) }
    Shortcut { sequence: "Shift+Left"; context: Qt.WindowShortcut; enabled: win.editing; onActivated: win.seekTo(editBar.playheadSec - 5) }
    Shortcut { sequence: "Shift+Right"; context: Qt.WindowShortcut; enabled: win.editing; onActivated: win.seekTo(editBar.playheadSec + 5) }
    Shortcut { sequence: "Alt+Left"; context: Qt.WindowShortcut; enabled: win.editing; onActivated: win.seekTo(editBar.playheadSec - 0.2) }
    Shortcut { sequence: "Alt+Right"; context: Qt.WindowShortcut; enabled: win.editing; onActivated: win.seekTo(editBar.playheadSec + 0.2) }
    Shortcut { sequence: "["; context: Qt.WindowShortcut; enabled: win.editing; onActivated: win.jumpToPause(-1) }
    Shortcut { sequence: "]"; context: Qt.WindowShortcut; enabled: win.editing; onActivated: win.jumpToPause(1) }
    Shortcut { sequence: "S"; context: Qt.WindowShortcut; autoRepeat: false; enabled: win.editing; onActivated: backend.split(editBar.playheadSec) }
    Shortcut { sequences: ["X", "Delete", "Backspace"]; context: Qt.WindowShortcut; autoRepeat: false; enabled: win.editing && !win.controlFocused; onActivated: win.removeOrRestore() }
    Shortcut { sequence: "Ctrl+Space"; context: Qt.WindowShortcut; autoRepeat: false; enabled: win.editing; onActivated: win.trimToPlayhead(true) }
    // Alt+Space is Omarchy's dictation key, so Hyprland takes it before the app sees it.
    Shortcut { sequence: "Ctrl+Shift+Space"; context: Qt.WindowShortcut; autoRepeat: false; enabled: win.editing; onActivated: win.trimToPlayhead(false) }
    Shortcut { sequence: "Z"; context: Qt.WindowShortcut; autoRepeat: false; enabled: win.editing; onActivated: editBar.toggleZoom() }
    Shortcut { sequence: "Ctrl+Z"; context: Qt.WindowShortcut; enabled: win.editing && backend.canUndo; onActivated: backend.undo() }
    Shortcut { sequences: ["Ctrl+Shift+Z", "Ctrl+Y"]; context: Qt.WindowShortcut; enabled: win.editing && backend.canRedo; onActivated: backend.redo() }
    Shortcut { sequence: "M"; context: Qt.WindowShortcut; autoRepeat: false; enabled: !win.finished && !win.overlayOpen; onActivated: backend.setMirror(!backend.mirror) }
    Shortcut { sequences: ["Q", "Ctrl+Q", "Ctrl+W"]; context: Qt.WindowShortcut; autoRepeat: false; enabled: !win.overlayOpen; onActivated: win.closeSafely() }
    Shortcut { sequences: ["?", "F1", "Ctrl+?"]; context: Qt.WindowShortcut; enabled: !win.overlayOpen; onActivated: helpDialog.open() }

    readonly property color textColor: light ? "#18181b" : "#eeeef0"
    readonly property color strongColor: light ? "#000000" : "#ffffff"
    readonly property color dimColor: light ? "#63636b" : "#8d8d96"
    readonly property color faintColor: light ? "#a1a1aa" : "#5c5c64"
    readonly property color surfaceColor: light ? "#ffffff" : "#202023"
    readonly property color borderColor: light ? "#d4d4d8" : "#39393e"
    readonly property color controlColor: light ? "#e4e4e7" : "#2c2c2f"
    readonly property color controlHoverColor: light ? "#d4d4d8" : "#3a3a3e"
    readonly property color flatHoverColor: light ? "#e9e9ec" : "#1f1f23"
    readonly property color roundColor: light ? "#e4e4e7" : "#26262a"
    readonly property color roundHoverColor: light ? "#d4d4d8" : "#34343a"
    readonly property color trackColor: light ? "#d4d4d8" : "#2a2a2e"
    readonly property color recordColor: "#f0605c"
    readonly property var icons: ({
        camera: "M4.5 6h9a2 2 0 0 1 2 2v8a2 2 0 0 1-2 2h-9a2 2 0 0 1-2-2V8a2 2 0 0 1 2-2z M15.5 10.5l6-3.5v10l-6-3.5z",
        microphone: "M12 3a3 3 0 0 1 3 3v5a3 3 0 0 1-6 0V6a3 3 0 0 1 3-3z M5.5 11a6.5 6.5 0 0 0 13 0 M12 17.5V21",
        chevron: "M6 9l6 6 6-6",
        mirror: "M3 7l5 5-5 5z M21 7l-5 5 5 5z M12 20v2 M12 14v2 M12 8v2 M12 2v2",
        back: "M4 12a8 8 0 1 0 2.4-5.7 M4 4v4.5h4.5",
        play: "M8 4.5v15l12.5-7.5z",
        pause: "M7 4.5h2a1 1 0 0 1 1 1v13a1 1 0 0 1-1 1H7a1 1 0 0 1-1-1v-13a1 1 0 0 1 1-1z M15 4.5h2a1 1 0 0 1 1 1v13a1 1 0 0 1-1 1h-2a1 1 0 0 1-1-1v-13a1 1 0 0 1 1-1z"
    })

    // 24×24 SVG paths, stroked like line icons unless filled.
    component Icon: Item {
        id: icon
        property string path
        property color color: win.textColor
        property bool filled: false
        implicitWidth: 16; implicitHeight: 16
        Shape {
            preferredRendererType: Shape.CurveRenderer
            scale: icon.width / 24; transformOrigin: Item.TopLeft
            ShapePath {
                strokeColor: icon.filled ? "transparent" : icon.color; strokeWidth: icon.filled ? 0 : 1.8
                fillColor: icon.filled ? icon.color : "transparent"
                capStyle: ShapePath.RoundCap; joinStyle: ShapePath.RoundJoin
                PathSvg { path: icon.path }
            }
        }
    }
    component ActionButton: Button {
        id: button
        property bool primary: false
        property string iconPath: ""
        property bool iconFilled: false
        // 0–1 fills the button as a progress bar; -1 is an ordinary button.
        property real progress: -1
        // Styled text shown in place of text, like a dialog choice's underlined letter.
        property string markup: ""
        padding: 14; topPadding: 10; bottomPadding: 10
        font.pixelSize: 13; font.weight: Font.DemiBold
        focusPolicy: Qt.TabFocus
        implicitHeight: 42
        readonly property color foreground: button.progress >= 0 ? win.textColor : button.primary ? win.accentForeground : button.flat && !button.hovered ? win.dimColor : win.textColor
        contentItem: Item {
            implicitWidth: label.implicitWidth; implicitHeight: label.implicitHeight
            Row {
                id: label
                anchors.centerIn: parent
                spacing: 8; opacity: button.enabled ? 1 : .4
                Icon { visible: button.iconPath !== ""; path: button.iconPath; filled: button.iconFilled; color: button.foreground; anchors.verticalCenter: parent.verticalCenter }
                Text { visible: button.text !== ""; text: button.markup || button.text; textFormat: button.markup ? Text.StyledText : Text.PlainText; font: button.font; color: button.foreground; anchors.verticalCenter: parent.verticalCenter }
            }
        }
        background: Rectangle {
            radius: win.cornerRadius; clip: true
            color: button.progress >= 0 ? win.controlColor : button.primary ? win.accent : button.flat ? (button.hovered ? win.flatHoverColor : "transparent") : button.hovered ? win.controlHoverColor : win.controlColor
            opacity: button.enabled ? 1 : .4
            border.width: button.activeFocus ? 2 : 0; border.color: button.primary ? win.accentForeground : win.accent
            Rectangle {
                visible: button.progress >= 0
                width: parent.width * Math.max(0, Math.min(1, button.progress)); height: parent.height
                radius: parent.radius; color: win.accent; opacity: .55
                Behavior on width { NumberAnimation { duration: 200 } }
            }
        }
        Keys.onReturnPressed: clicked()
        Keys.onEnterPressed: clicked()
        HoverHandler { cursorShape: Qt.PointingHandCursor }
    }
    component ThemedDialog: Dialog {
        id: dialog
        focus: true
        Material.roundedScale: win.cornerRadius
        Material.elevation: 0
        background: Rectangle { color: win.surfaceColor; radius: win.cornerRadius; border.color: win.borderColor }
        Overlay.modal: Rectangle { color: "#99000000" }
        header: Label {
            text: dialog.title; color: win.textColor; font.pixelSize: 22
            padding: 24; bottomPadding: 0; elide: Text.ElideRight
        }
        footer: DialogButtonBox {
            LayoutMirroring.enabled: win.rightToLeft; LayoutMirroring.childrenInherit: true
            Material.roundedScale: win.cornerRadius
            background: Item { }
            visible: count > 0
            delegate: ActionButton { }
        }
        // The choice Enter takes when the dialog opens.
        property Item defaultButton: null
        onOpened: if (defaultButton) defaultButton.forceActiveFocus()
        onClosed: liveVideo.forceActiveFocus()
    }
    // A dialog choice, as in Plain and Omawrite: "<u>D</u>iscard" is pressed by D
    // or Alt+D, and Tab or the arrow keys move along the row, wrapping around.
    component ChoiceButton: ActionButton {
        id: choice
        text: markup.replace(/<\/?u>/g, "")
        readonly property string key: (markup.match(/<u>(.)<\/u>/) || ["", ""])[1].toUpperCase()
        Shortcut { sequences: choice.key ? [choice.key, "Alt+" + choice.key] : []; enabled: choice.visible && choice.enabled; onActivated: choice.clicked() }
        function step(by) {
            const row = Array.from(parent.children).filter(item => item.visible && item.markup !== undefined)
            row[(row.indexOf(choice) + by + row.length) % row.length].forceActiveFocus()
        }
        Keys.onTabPressed: step(1)
        Keys.onBacktabPressed: step(-1)
        Keys.onLeftPressed: step(win.rightToLeft ? 1 : -1)
        Keys.onRightPressed: step(win.rightToLeft ? -1 : 1)
    }
    // A source reads as quiet text with an icon; the dropdown appears on click.
    component SourceChoice: ComboBox {
        id: choice
        property string iconPath
        property string detail: ""
        property real maximumTextWidth: 260
        textRole: "label"
        focusPolicy: Qt.TabFocus
        implicitHeight: 26
        leftPadding: 0; rightPadding: 0; topPadding: 0; bottomPadding: 0
        font.pixelSize: 13
        Material.accent: win.accent
        indicator: Item { }
        background: Item { }
        contentItem: RowLayout {
            spacing: 8
            Icon { path: choice.iconPath; color: win.dimColor }
            Label {
                Layout.maximumWidth: choice.maximumTextWidth; elide: Text.ElideRight; font: choice.font
                text: choice.displayText
                color: choice.activeFocus ? win.accent : choice.enabled ? (choice.hovered ? win.strongColor : win.textColor) : win.dimColor
            }
            Icon { visible: choice.enabled; path: win.icons.chevron; implicitWidth: 12; implicitHeight: 12; color: win.dimColor }
        }
        popup.width: Math.max(280, choice.width)
        popup.background: Rectangle { color: win.surfaceColor; radius: win.cornerRadius; border.color: win.borderColor }
        ToolTip {
            visible: choice.hovered && choice.currentText !== ""
            text: choice.detail !== "" ? choice.currentText + "\n" + choice.detail : choice.currentText
            background: Rectangle { color: "#303037"; radius: win.cornerRadius }
        }
        HoverHandler { cursorShape: choice.enabled ? Qt.PointingHandCursor : Qt.ArrowCursor }
    }
    component ShortcutList: GridLayout {
        id: list
        property string heading
        property var rows: []
        columns: 2; columnSpacing: 16; rowSpacing: 6
        Label { Layout.columnSpan: 2; Layout.bottomMargin: 4; text: list.heading; font.pixelSize: 14; font.weight: Font.DemiBold }
        Repeater {
            model: list.rows.length * 2
            Label {
                required property int index
                text: list.rows[Math.floor(index / 2)][index % 2]; font.pixelSize: 13
                font.family: index % 2 ? Qt.application.font.family : "monospace"
                color: index % 2 ? win.textColor : win.accent
                Layout.fillWidth: index % 2 === 1; wrapMode: index % 2 ? Text.WordWrap : Text.NoWrap
            }
        }
    }
    // Round shutter: record, stop a take, play/pause a finished clip.
    component Shutter: AbstractButton {
        id: shutter
        focusPolicy: Qt.TabFocus
        implicitWidth: 64; implicitHeight: 64
        readonly property bool recording: backend.takeActive
        readonly property bool playing: player.playbackState === MediaPlayer.PlayingState
        opacity: enabled ? 1 : .4
        Rectangle {
            anchors.fill: parent; radius: width / 2
            color: win.finished ? (shutter.hovered ? win.roundHoverColor : win.roundColor) : "transparent"
            border.width: win.finished ? (shutter.activeFocus ? 2 : 0) : 3
            border.color: shutter.activeFocus ? win.accent : shutter.recording ? win.recordColor : win.textColor
        }
        Rectangle {
            visible: !win.finished
            anchors.centerIn: parent
            width: shutter.recording ? 22 : 50; height: width
            radius: shutter.recording ? Math.min(5, win.cornerRadius + 2) : width / 2
            color: shutter.recording ? win.recordColor : win.accent
            scale: shutter.pressed ? .9 : shutter.hovered ? .96 : 1
            Behavior on width { NumberAnimation { duration: 120; easing.type: Easing.OutCubic } }
            Behavior on scale { NumberAnimation { duration: 80 } }
        }
        Icon {
            visible: win.finished; filled: true
            anchors.centerIn: parent; anchors.horizontalCenterOffset: shutter.playing ? 0 : 2
            implicitWidth: 24; implicitHeight: 24
            path: shutter.playing ? win.icons.pause : win.icons.play
        }
        Keys.onReturnPressed: clicked()
        Keys.onEnterPressed: clicked()
        HoverHandler { cursorShape: Qt.PointingHandCursor }
    }

    ColumnLayout {
        anchors.fill: parent; spacing: 0
        LayoutMirroring.enabled: win.rightToLeft
        LayoutMirroring.childrenInherit: true
        Rectangle {
            Layout.fillWidth: true; Layout.fillHeight: true; Layout.minimumHeight: 120
            color: "black"; clip: true
            VideoOutput { id: liveVideo; objectName: "liveVideo"; anchors.fill: parent; visible: !win.finished; fillMode: VideoOutput.PreserveAspectFit; focus: true; mirrored: backend.mirror }
            // Hold the last frame at the end of the file rather than clearing to black.
            VideoOutput { id: clipVideo; objectName: "clipVideo"; endOfStreamPolicy: VideoOutput.KeepLastFrame; anchors.fill: parent; visible: win.finished; fillMode: VideoOutput.PreserveAspectFit }
            MouseArea { anchors.fill: parent; onClicked: { liveVideo.forceActiveFocus(); if (win.finished) win.togglePlayback() } }
            Column {
                anchors.centerIn: parent; width: Math.min(400, parent.width-40); spacing: 16
                // Only for when there is no usable picture; progress lives in the timeline and Save button.
                objectName: "statusOverlay"
                visible: backend.state === "unavailable" || backend.state === "starting"
                Label {
                    width: parent.width; horizontalAlignment: Text.AlignHCenter; wrapMode: Text.WordWrap; font.pixelSize: 15
                    color: "#eeeef0"
                    text: backend.state === "starting" ? qsTr("Connecting your camera and microphone…") : backend.message
                }
                ActionButton { anchors.horizontalCenter: parent.horizontalCenter; visible: backend.state === "unavailable"; text: qsTr("Retry"); onClicked: backend.retry() }
            }
            Rectangle {
                visible: backend.message !== "" && backend.state !== "unavailable" && !win.busy
                anchors.bottom: parent.bottom; anchors.horizontalCenter: parent.horizontalCenter; anchors.bottomMargin: 16
                width: Math.min(messageText.implicitWidth + 28, parent.width - 32); height: messageText.implicitHeight + 16
                radius: win.cornerRadius; color: "#dd141416"
                Label { id: messageText; anchors.centerIn: parent; width: parent.width - 28; text: backend.message; color: win.accent; font.pixelSize: 12; wrapMode: Text.WordWrap; horizontalAlignment: Text.AlignHCenter }
            }
        }
        // The mic level under the live frame, with a peak tick. The editor has its own timeline.
        Item {
            visible: !win.finished && backend.state !== "finalizing"
            Layout.fillWidth: true; implicitHeight: 5; z: 1
            Rectangle {
                id: meter; anchors.fill: parent; color: win.trackColor
                readonly property real fraction: backend.audioEnabled ? Math.max(0, Math.min(1, (backend.level + 60) / 60)) : 0
                readonly property real peakFraction: backend.audioEnabled ? Math.max(0, Math.min(1, (backend.peakLevel + 60) / 60)) : 0
                Rectangle {
                    width: meter.fraction * parent.width; height: parent.height
                    color: backend.clipping || backend.level >= -3 ? win.recordColor : backend.level >= -12 ? (win.light ? "#c9a227" : "#e2c77c") : (win.light ? "#5f9e59" : "#8fc38a")
                }
                Rectangle { visible: meter.peakFraction > 0; x: meter.peakFraction * (parent.width - width); width: 2; height: parent.height; color: backend.clipping ? win.recordColor : win.light ? "#52525b" : "#c9c9d0" }
                Accessible.role: Accessible.Indicator
                Accessible.name: qsTr("Microphone level: %1").arg(backend.meterText)
            }
        }
        Item {
            visible: win.finished || backend.state === "finalizing"; z: 1
            Layout.fillWidth: true; Layout.topMargin: 16; Layout.leftMargin: 16; Layout.rightMargin: 16
            implicitHeight: editBar.implicitHeight
            // Holds the timeline's place while the take finalizes, so the filmstrip fills in right here.
            Rectangle {
                id: finishing; objectName: "finishingStrip"
                visible: backend.state === "finalizing"
                anchors.fill: parent; anchors.topMargin: 3; anchors.bottomMargin: 3
                radius: Math.min(6, win.cornerRadius); color: win.light ? "#e4e4e7" : "#1c1c1e"; clip: true
                Rectangle {
                    id: sweep
                    width: parent.width / 4; height: 2; anchors.bottom: parent.bottom
                    color: win.accent
                    NumberAnimation on x {
                        running: finishing.visible; loops: Animation.Infinite
                        from: -sweep.width; to: finishing.width; duration: 1100; easing.type: Easing.InOutSine
                    }
                }
                Label { anchors.centerIn: parent; text: qsTr("Finishing your take…"); color: win.dimColor; font.pixelSize: 12 }
            }
            EditBar {
                id: editBar; objectName: "editBar"
                visible: win.finished
                anchors.fill: parent
                enabled: !win.busy
                accent: win.accent; accentForeground: win.accentForeground
                cornerRadius: win.cornerRadius
                onScrub: seconds => { player.pause(); player.position = Math.round(seconds * 1000) }
            }
        }
        RowLayout {
            Layout.fillWidth: true; Layout.preferredHeight: 104; Layout.maximumHeight: 104
            Layout.leftMargin: 22; Layout.rightMargin: 16; spacing: 16
            Item {
                Layout.fillWidth: true; Layout.preferredWidth: 1; implicitHeight: 64
                ColumnLayout {
                    id: sources; visible: !win.finished; spacing: 2
                    anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                    width: parent.width
                    SourceChoice {
                        id: cameraChoice; iconPath: win.icons.camera; detail: backend.formatLabel
                        maximumTextWidth: Math.min(260, sources.width - 44)
                        model: backend.cameras; currentIndex: backend.cameraIndex
                        enabled: !backend.takeActive && !win.busy
                        onActivated: index => { backend.selectCamera(index); liveVideo.forceActiveFocus() }
                        Accessible.name: qsTr("Camera")
                    }
                    SourceChoice {
                        id: microphoneChoice; iconPath: win.icons.microphone
                        maximumTextWidth: Math.min(260, sources.width - 44)
                        model: backend.microphones; currentIndex: backend.microphoneIndex
                        enabled: !backend.takeActive && !win.busy
                        onActivated: index => { backend.selectMicrophone(index); liveVideo.forceActiveFocus() }
                        Accessible.name: qsTr("Microphone")
                    }
                }
                ActionButton {
                    objectName: "newRecording"
                    visible: win.finished; flat: true; iconPath: win.icons.back; text: qsTr("New recording")
                    anchors.left: parent.left; anchors.leftMargin: -14; anchors.verticalCenter: parent.verticalCenter
                    enabled: !win.busy && !backend.dialogOpen
                    onClicked: win.leaveTake("new")
                }
            }
            RowLayout {
                spacing: 18
                Label {
                    Layout.preferredWidth: 90; horizontalAlignment: Text.AlignRight
                    text: win.finished ? win.preciseTime(editBar.playheadSec) : win.time(backend.duration)
                    font.family: "monospace"; font.pixelSize: win.finished ? 13 : 18
                    color: win.finished ? win.dimColor : backend.state === "recording" ? win.textColor : backend.takeActive ? win.dimColor : win.faintColor
                }
                Shutter {
                    id: recordButton
                    enabled: !win.busy && !backend.dialogOpen && (win.finished || backend.ready || backend.takeActive)
                    Accessible.name: win.finished ? qsTr("Play or pause clip") : backend.takeActive ? qsTr("Stop") : qsTr("Record")
                    onClicked: {
                        if (win.finished) win.togglePlayback()
                        else if (backend.takeActive) backend.finish()
                        else backend.toggleRecording()
                        liveVideo.forceActiveFocus()
                    }
                }
                Item {
                    Layout.preferredWidth: 90; implicitHeight: 36
                    RoundButton {
                        id: pauseButton
                        visible: backend.takeActive; enabled: !win.busy
                        anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                        width: 40; height: 40; padding: 0; flat: true
                        focusPolicy: Qt.TabFocus
                        readonly property bool paused: backend.state === "paused"
                        Accessible.name: paused ? qsTr("Resume") : qsTr("Pause")
                        ToolTip.visible: hovered; ToolTip.text: paused ? qsTr("Resume (Space)") : qsTr("Pause (Space)")
                        background: Rectangle {
                            radius: width / 2; color: pauseButton.hovered ? win.roundHoverColor : win.roundColor
                            border.width: pauseButton.activeFocus ? 2 : 0; border.color: win.accent
                        }
                        contentItem: Item {
                            Icon { visible: !pauseButton.paused; anchors.centerIn: parent; filled: true; path: win.icons.pause }
                            Rectangle { visible: pauseButton.paused; anchors.centerIn: parent; width: 14; height: 14; radius: 7; color: win.recordColor }
                        }
                        onClicked: { backend.toggleRecording(); liveVideo.forceActiveFocus() }
                        HoverHandler { cursorShape: Qt.PointingHandCursor }
                    }
                    Label {
                        visible: win.finished; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                        text: win.preciseTime(backend.keptDuration); font.family: "monospace"; font.pixelSize: 13; color: win.dimColor
                        ToolTip.visible: keptHover.hovered; ToolTip.text: qsTr("Length of all clips")
                        HoverHandler { id: keptHover }
                    }
                }
            }
            RowLayout {
                Layout.fillWidth: true; Layout.preferredWidth: 1; spacing: 8
                Item { Layout.fillWidth: true }
                // Quiet on purpose: a preference, not part of recording. Brighter while mirrored.
                RoundButton {
                    id: mirrorButton; objectName: "mirrorButton"
                    visible: !win.finished
                    // Implicit size, since the row layout ignores width and height.
                    implicitWidth: 36; implicitHeight: 36; padding: 0; flat: true
                    focusPolicy: Qt.TabFocus; hoverEnabled: true
                    Accessible.name: backend.mirror ? qsTr("Stop mirroring the preview") : qsTr("Mirror the preview")
                    // The glyph's right edge lines up with where the camera and microphone icons start on the left.
                    Layout.rightMargin: -2
                    ToolTip {
                        objectName: "mirrorTip"; visible: mirrorButton.hovered
                        text: (backend.mirror ? qsTr("Stop mirroring the preview") : qsTr("Mirror the preview")) + " (M)"
                    }
                    background: Rectangle {
                        radius: width / 2; color: mirrorButton.hovered ? win.roundHoverColor : "transparent"
                        border.width: mirrorButton.activeFocus ? 2 : 0; border.color: win.accent
                    }
                    contentItem: Item {
                        Icon {
                            anchors.centerIn: parent; width: 20; height: 20; path: win.icons.mirror
                            color: mirrorButton.hovered ? win.strongColor : backend.mirror ? win.dimColor : win.faintColor
                        }
                    }
                    onClicked: { backend.setMirror(!backend.mirror); liveVideo.forceActiveFocus() }
                    HoverHandler { cursorShape: Qt.PointingHandCursor }
                }
                ActionButton {
                    objectName: "saveButton"
                    readonly property bool saving: backend.state === "saving"
                    visible: win.finished; primary: true
                    // Stays at full strength while saving: it shows the progress instead of the video.
                    enabled: !backend.dialogOpen
                    Layout.minimumWidth: 116
                    progress: saving ? backend.saveProgress : -1
                    text: saving ? (backend.saveProgress > 0 ? qsTr("Saving %1%").arg(Math.floor(backend.saveProgress * 100)) : qsTr("Saving…")) : qsTr("Save")
                    onClicked: { if (saving) return; player.pause(); backend.save() }
                }
            }
        }
    }
    MediaPlayer {
        id: player; source: win.finished ? backend.clip : ""
        videoOutput: clipVideo
        audioOutput: win.playbackOutput
        // Play only the clips: hop over gaps and stop after the last clip.
        onPositionChanged: pos => {
            if (playbackState === MediaPlayer.PlayingState) {
                var t = pos / 1000, next = win.playableFrom(t)
                // Past the last clip: stop where we are. Seeking to its end could land past the final frame.
                if (next < 0) { pause(); editBar.playheadSec = backend.clips[backend.clips.length - 1].end; return }
                if (next - t > 0.05) { position = Math.round(next * 1000); return }
            }
            if (!editBar.interacting) editBar.playheadSec = pos / 1000
        }
        // Show the first kept frame rather than black until Play, once per clip.
        property bool primed: false
        onSourceChanged: { editBar.playheadSec = 0; primed = false }
        onMediaStatusChanged: {
            if (!primed && mediaStatus === MediaPlayer.LoadedMedia && backend.clips.length > 0) {
                primed = true
                pause(); win.seekTo(backend.clips[0].start)
            }
        }
    }
    Component { id: playbackAudio; AudioOutput {} }
    ThemedDialog {
        id: closeDialog; anchors.centerIn: parent; modal: true; title: qsTr("Quit and discard this take?")
        closePolicy: Popup.CloseOnEscape
        defaultButton: stopAndEdit
        ColumnLayout {
            LayoutMirroring.enabled: win.rightToLeft; LayoutMirroring.childrenInherit: true
            spacing: 16
            Label { text: qsTr("Quitting deletes the take you're recording. Stop to edit and save it first."); wrapMode: Text.WordWrap; Layout.maximumWidth: 420 }
            RowLayout {
                Layout.alignment: Qt.AlignRight
                ChoiceButton { markup: qsTr("<u>K</u>eep recording"); onClicked: closeDialog.close() }
                ChoiceButton { markup: qsTr("<u>D</u>iscard and quit"); onClicked: { closeDialog.close(); backend.discardAndClose() } }
                ChoiceButton { id: stopAndEdit; markup: qsTr("<u>S</u>top and edit"); primary: true; onClicked: { closeDialog.close(); backend.finish() } }
            }
        }
    }
    ThemedDialog {
        id: unsavedDialog; objectName: "unsavedDialog"
        anchors.centerIn: parent; modal: true; title: qsTr("Discard this take?")
        width: Math.min(win.width-40,460)
        closePolicy: Popup.CloseOnEscape
        defaultButton: unsavedSave
        property string action: "new"
        ColumnLayout {
            LayoutMirroring.enabled: win.rightToLeft; LayoutMirroring.childrenInherit: true
            width: parent.width; spacing: 16
            Label {
                Layout.fillWidth: true; wrapMode: Text.WordWrap
                text: unsavedDialog.action === "quit" ? qsTr("You haven't saved this take since your last change. Quitting deletes it.")
                                                      : qsTr("You haven't saved this take since your last change. Starting a new recording deletes it.")
            }
            RowLayout {
                Layout.alignment: Qt.AlignRight
                ChoiceButton { markup: qsTr("<u>C</u>ancel"); onClicked: unsavedDialog.close() }
                ChoiceButton { objectName: "unsavedDiscard"; markup: unsavedDialog.action === "quit" ? qsTr("<u>D</u>iscard and quit") : qsTr("<u>D</u>iscard"); onClicked: { unsavedDialog.close(); win.leave(unsavedDialog.action) } }
                ChoiceButton { id: unsavedSave; objectName: "unsavedSave"; markup: qsTr("<u>S</u>ave…"); primary: true; onClicked: { unsavedDialog.close(); backend.save() } }
            }
        }
    }
    ThemedDialog {
        id: restartDialog; objectName: "restartDialog"
        anchors.centerIn: parent; modal: true; title: qsTr("Discard this clip and start over?")
        width: Math.min(win.width-40,460)
        closePolicy: Popup.CloseOnEscape
        enter: Transition { }
        exit: Transition { }
        defaultButton: restartConfirm
        ColumnLayout {
            LayoutMirroring.enabled: win.rightToLeft; LayoutMirroring.childrenInherit: true
            width: parent.width; spacing: 16
            Label { Layout.fillWidth: true; text: qsTr("This deletes the current take. Anything you saved stays where you saved it."); wrapMode: Text.WordWrap }
            RowLayout {
                Layout.alignment: Qt.AlignRight
                ChoiceButton { id: restartCancel; objectName: "restartCancel"; markup: qsTr("<u>C</u>ancel"); onClicked: restartDialog.reject() }
                ChoiceButton { id: restartConfirm; objectName: "restartConfirm"; markup: qsTr("<u>D</u>iscard"); primary: true; onClicked: restartDialog.accept() }
            }
        }
        onAccepted: { player.stop(); backend.discardCurrent() }
    }
    ThemedDialog {
        id: overwriteDialog; objectName: "overwriteDialog"; anchors.centerIn: parent; modal: true; title: qsTr("Replace the existing MP4?")
        property string targetPath: ""
        width: Math.min(win.width-40,460)
        closePolicy: Popup.CloseOnEscape
        defaultButton: overwriteReplace
        ColumnLayout {
            LayoutMirroring.enabled: win.rightToLeft; LayoutMirroring.childrenInherit: true
            width: parent.width; spacing: 16
            Label { Layout.fillWidth: true; text: qsTr("%1 already exists.").arg(overwriteDialog.targetPath); wrapMode: Text.WrapAnywhere }
            RowLayout {
                Layout.alignment: Qt.AlignRight
                ChoiceButton { markup: qsTr("<u>C</u>ancel"); onClicked: overwriteDialog.reject() }
                ChoiceButton { id: overwriteReplace; objectName: "overwriteReplace"; markup: qsTr("<u>R</u>eplace"); primary: true; onClicked: overwriteDialog.accept() }
            }
        }
        onAccepted: backend.confirmOverwrite(true)
        onRejected: backend.confirmOverwrite(false)
    }
    ThemedDialog {
        id: helpDialog; objectName: "helpDialog"; anchors.centerIn: parent; modal: true; title: qsTr("Keyboard shortcuts"); standardButtons: Dialog.Close
        width: Math.min(implicitWidth, win.width - 24); height: Math.min(implicitHeight, win.height - 24)
        // The lists side by side, or one over the other and scrolling where the window is too small.
        contentItem: Flickable {
            id: shortcuts
            implicitWidth: recordingKeys.implicitWidth + editingKeys.implicitWidth + 40; implicitHeight: keyLists.implicitHeight
            contentHeight: keyLists.implicitHeight; clip: true; boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar {}
            function scroll(by) { contentY = Math.max(0, Math.min(contentHeight - height, contentY + by)) }
            Shortcut { sequence: "Up"; enabled: helpDialog.visible; onActivated: shortcuts.scroll(-40) }
            Shortcut { sequence: "Down"; enabled: helpDialog.visible; onActivated: shortcuts.scroll(40) }
            Shortcut { sequence: "PgUp"; enabled: helpDialog.visible; onActivated: shortcuts.scroll(-shortcuts.height * 0.9) }
            Shortcut { sequence: "PgDown"; enabled: helpDialog.visible; onActivated: shortcuts.scroll(shortcuts.height * 0.9) }
            GridLayout {
                id: keyLists; objectName: "keyLists"
                LayoutMirroring.enabled: win.rightToLeft; LayoutMirroring.childrenInherit: true
                width: parent.width - (columns === 1 ? 14 : 0) // the scroll bar's room
                columns: helpDialog.implicitWidth > win.width - 24 ? 1 : 2
                columnSpacing: 40; rowSpacing: 20
                ShortcutList {
                    id: recordingKeys
                    Layout.alignment: Qt.AlignTop; heading: qsTr("Recording")
                    rows: [["Space", qsTr("Record / pause / resume")], ["Enter", qsTr("Stop and edit")], ["Esc", qsTr("Discard and start over")], ["M", qsTr("Mirror the preview")], ["Q", qsTr("Quit (Ctrl+Q, Ctrl+W)")], ["?", qsTr("Show shortcuts (F1)")]]
                }
                ShortcutList {
                    id: editingKeys
                    Layout.alignment: Qt.AlignTop; heading: qsTr("Editing")
                    rows: [["Space", qsTr("Play / pause")], ["← →", qsTr("Move 1 s (Shift 5 s, Alt 0.2 s)")], ["[ ]", qsTr("Previous / next pause or clip edge")],
                           ["S", qsTr("Split the clip at the playhead")], ["X", qsTr("Remove the clip, or restore the gap")],
                           ["Ctrl+Space", qsTr("Clip start to playhead")], ["Ctrl+Shift+Space", qsTr("Clip end to playhead")],
                           ["Ctrl+Z", qsTr("Undo (Ctrl+Shift+Z redo)")], ["Z", qsTr("Zoom to the clip")], ["Ctrl+S", qsTr("Save")], ["Esc", qsTr("Discard and start over")]]
                }
            }
        }
    }
}
