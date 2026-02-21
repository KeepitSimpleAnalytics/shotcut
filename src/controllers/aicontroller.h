/*
 * Copyright (c) 2026 Meltytech, LLC
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef AICONTROLLER_H
#define AICONTROLLER_H

#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QSet>

class QWebSocket;
class QWebSocketServer;

class AiController : public QObject
{
    Q_OBJECT
public:
    explicit AiController(QObject *parent = nullptr);
    ~AiController();

    void start();
    void stop();
    void broadcastEvent(const QString &event, const QJsonObject &data);

private slots:
    void onNewConnection();
    void onTextMessageReceived(const QString &message);
    void onSocketDisconnected();

private:
    void handleCommand(const QJsonObject &cmd, QWebSocket *client);
    void sendResponse(QWebSocket *client, int id, const QJsonObject &result);
    void sendError(QWebSocket *client, int id, const QString &error);

    // State queries
    QJsonObject queryProject();
    QJsonObject queryTimeline();
    QJsonObject querySelection();
    QJsonObject queryClipFilters(int trackIndex, int clipIndex);
    QJsonObject queryMarkers();
    QJsonObject querySubtitles();
    QJsonObject queryPlaylist();
    QJsonObject queryAvailableFilters();
    QJsonObject queryActions();

    // Editing commands
    QJsonObject cmdAppendClip(const QJsonObject &params);
    QJsonObject cmdInsertClip(const QJsonObject &params);
    QJsonObject cmdOverwriteClip(const QJsonObject &params);
    QJsonObject cmdRemoveClip(const QJsonObject &params);
    QJsonObject cmdLiftClip(const QJsonObject &params);
    QJsonObject cmdSplitClip(const QJsonObject &params);
    QJsonObject cmdMoveClip(const QJsonObject &params);
    QJsonObject cmdTrimClipIn(const QJsonObject &params);
    QJsonObject cmdTrimClipOut(const QJsonObject &params);
    QJsonObject cmdFadeIn(const QJsonObject &params);
    QJsonObject cmdFadeOut(const QJsonObject &params);
    QJsonObject cmdAddTrack(const QJsonObject &params);
    QJsonObject cmdRemoveTrack(const QJsonObject &params);
    QJsonObject cmdMuteTrack(const QJsonObject &params);
    QJsonObject cmdHideTrack(const QJsonObject &params);
    QJsonObject cmdLockTrack(const QJsonObject &params);
    QJsonObject cmdAddFilter(const QJsonObject &params);
    QJsonObject cmdRemoveFilter(const QJsonObject &params);
    QJsonObject cmdSetFilterParam(const QJsonObject &params);
    QJsonObject cmdAddMarker(const QJsonObject &params);
    QJsonObject cmdRemoveMarker(const QJsonObject &params);
    QJsonObject cmdTriggerAction(const QJsonObject &params);
    QJsonObject cmdSeek(const QJsonObject &params);
    QJsonObject cmdUndo(const QJsonObject &params);
    QJsonObject cmdRedo(const QJsonObject &params);
    QJsonObject cmdOpen(const QJsonObject &params);
    QJsonObject cmdSave(const QJsonObject &params);

    // Vision / audio analysis
    QJsonObject cmdCaptureFrame(const QJsonObject &params);
    QJsonObject cmdCaptureFrames(const QJsonObject &params);
    QJsonObject cmdGetAudioLevels(const QJsonObject &params);

    QWebSocketServer *m_server = nullptr;
    QList<QWebSocket *> m_clients;
    QSet<QWebSocket *> m_authenticated;
};

#endif // AICONTROLLER_H
