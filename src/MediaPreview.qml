import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtMultimedia
import "Format.js" as Format

// Video and audio, playing as soon as they show, through Qt Multimedia's
// FFmpeg backend. Click the picture or press K to pause.
Item {
    id: media

    readonly property bool isVideo: previewer.viewer === "video"
    readonly property bool playing: player.playbackState === MediaPlayer.PlayingState

    function toggle() { media.playing ? player.pause() : player.play() }
    function seek(seconds) { player.position = Math.max(0, Math.min(player.duration, player.position + seconds * 1000)) }

    // In the language's digits, so its labels read the language too.
    function clock(ms) {
        const total = Math.floor(ms / 1000)
        const h = Math.floor(total / 3600)
        const m = Math.floor(total / 60) % 60
        const s = total % 60
        const two = v => (v < 10 ? Format.integer(0) : "") + Format.integer(v)
        return h > 0 ? Format.integer(h) + ":" + two(m) + ":" + two(s) : Format.integer(m) + ":" + two(s)
    }

    // Starts each newly loaded file once on the next turn of the event loop;
    // Qt 6's MediaPlayer.autoPlay only fires for a player's first source, and
    // calling play() on every LoadedMedia would unpause after seeking.
    Timer {
        id: autoStart
        interval: 0
        onTriggered: {
            if (!player.autoStartPending || player.mediaStatus !== MediaPlayer.LoadedMedia
                    || player.playbackState !== MediaPlayer.StoppedState)
                return
            player.autoStartPending = false
            player.play()
        }
    }

    MediaPlayer {
        id: player
        property bool autoStartPending: false
        source: previewer.url
        videoOutput: video
        audioOutput: AudioOutput { }
        onSourceChanged: {
            autoStart.stop()
            autoStartPending = source.toString().length > 0
            if (autoStartPending && mediaStatus === MediaPlayer.LoadedMedia)
                autoStart.restart()
        }
        onMediaStatusChanged: {
            if (autoStartPending && mediaStatus === MediaPlayer.LoadedMedia)
                autoStart.restart()
            else if (mediaStatus === MediaPlayer.InvalidMedia || mediaStatus === MediaPlayer.NoMedia) {
                autoStartPending = false
                autoStart.stop()
            }
        }
        onPlaybackStateChanged: {
            if (playbackState !== MediaPlayer.StoppedState) {
                autoStartPending = false
                autoStart.stop()
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true

            VideoOutput {
                id: video
                anchors.fill: parent
                visible: media.isVideo
                fillMode: VideoOutput.PreserveAspectFit
            }

            // Audio shows its cover art when the file has one (the installed
            // thumbnailer pulls it out), and its title and artist.
            ColumnLayout {
                anchors.centerIn: parent
                visible: !media.isVideo
                spacing: 16
                Image {
                    id: cover
                    Layout.alignment: Qt.AlignHCenter
                    Layout.preferredWidth: 320
                    Layout.preferredHeight: 320
                    visible: status === Image.Ready
                    fillMode: Image.PreserveAspectFit
                    asynchronous: true
                    source: !media.isVideo && previewer.item.path ? Format.thumb(previewer.item.path, previewer.item.mime, 512, previewer.item.modified) : ""
                }
                Glyph {
                    Layout.alignment: Qt.AlignHCenter
                    visible: !cover.visible
                    name: "audio"
                    size: 120
                    scaled: false
                    stroke: 1.2
                    color: theme.accent
                }
                FolioText {
                    Layout.alignment: Qt.AlignHCenter
                    text: player.metaData.stringValue(MediaMetaData.Title) || previewer.item.name || ""
                    color: theme.brightForeground
                    size: 16
                    font.weight: Font.DemiBold
                }
                FolioText {
                    Layout.alignment: Qt.AlignHCenter
                    text: player.metaData.stringValue(MediaMetaData.ContributingArtist) || player.metaData.stringValue(MediaMetaData.AlbumArtist) || ""
                    visible: text.length > 0
                    color: theme.secondaryForeground
                }
            }

            TapHandler { onTapped: media.toggle() }

            FolioText {
                anchors.centerIn: parent
                width: parent.width - 96
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                visible: player.error !== MediaPlayer.NoError
                text: qsTr("Couldn't play this file: %1").arg(player.errorString)
                color: theme.foreground
            }
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: Math.max(Math.round(52 * theme.textScale), Math.ceil(controlsRow.implicitHeight) + 8)
            color: theme.background

            // Time runs left to right in every language, as the seek keys
            // (Shift+← back, Shift+→ ahead) do.
            RowLayout {
                id: controlsRow
                anchors.fill: parent
                anchors.leftMargin: 16
                anchors.rightMargin: 24
                spacing: 12
                LayoutMirroring.enabled: false
                LayoutMirroring.childrenInherit: true
                IconButton {
                    glyph: media.playing ? "pause" : "play"
                    text: media.playing ? qsTr("Pause (K)") : qsTr("Play (K)")
                    onClicked: media.toggle()
                }
                FolioText {
                    text: { translator.language; return media.clock(player.position) }
                    color: theme.foreground
                    size: 12
                }
                Slider {
                    Layout.fillWidth: true
                    from: 0
                    to: Math.max(1, player.duration)
                    value: player.position
                    enabled: player.seekable
                    focusPolicy: Qt.NoFocus
                    onMoved: player.position = value
                }
                FolioText {
                    text: { translator.language; return media.clock(player.duration) }
                    color: theme.secondaryForeground
                    size: 12
                }
            }
        }
    }
}
