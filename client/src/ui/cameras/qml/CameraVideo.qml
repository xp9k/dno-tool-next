import QtQuick
import QtMultimedia

// Видео плитки камеры: кадры приходят в videoSink из C++, подписи рисует виджет поверх.
Rectangle {
    color: "#10151c"
    property alias videoSink: video.videoSink
    property real videoOpacity: 1.0

    VideoOutput {
        id: video
        anchors.fill: parent
        fillMode: VideoOutput.PreserveAspectFit
        opacity: parent.videoOpacity
    }
}
