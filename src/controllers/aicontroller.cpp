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

#include "aicontroller.h"

#include "Logger.h"
#include "actions.h"
#include "commands/filtercommands.h"
#include "commands/markercommands.h"
#include "commands/timelinecommands.h"
#include "controllers/filtercontroller.h"
#include "mainwindow.h"
#include "mltcontroller.h"
#include "models/markersmodel.h"
#include "models/metadatamodel.h"
#include "models/multitrackmodel.h"
#include "models/subtitlesmodel.h"
#include "settings.h"

#include "docks/playlistdock.h"
#include "docks/timelinedock.h"
#include "models/attachedfiltersmodel.h"
#include "models/playlistmodel.h"
#include "player.h"

#include <MltMultitrack.h>
#include <MltProducer.h>

#include <QBuffer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUndoStack>
#include <QWebSocket>
#include <QWebSocketServer>

AiController::AiController(QObject *parent)
    : QObject(parent)
{
}

AiController::~AiController()
{
    stop();
}

void AiController::start()
{
    if (m_server)
        return;

    int port = Settings.aiServerPort();
    m_server = new QWebSocketServer(QStringLiteral("ShotcutAI"), QWebSocketServer::NonSecureMode,
                                    this);

    if (m_server->listen(QHostAddress::LocalHost, port)) {
        LOG_INFO() << "AI controller WebSocket server listening on port" << port;
        connect(m_server, &QWebSocketServer::newConnection, this, &AiController::onNewConnection);
    } else {
        LOG_ERROR() << "AI controller failed to listen on port" << port;
        delete m_server;
        m_server = nullptr;
    }
}

void AiController::stop()
{
    if (!m_server)
        return;

    for (auto *client : m_clients)
        client->close();
    m_clients.clear();
    m_authenticated.clear();
    m_server->close();
    delete m_server;
    m_server = nullptr;
    LOG_INFO() << "AI controller WebSocket server stopped";
}

void AiController::onNewConnection()
{
    auto *socket = m_server->nextPendingConnection();
    if (!socket)
        return;

    LOG_INFO() << "AI controller: new client connected";
    m_clients.append(socket);

    // If no token is configured, auto-authenticate
    if (Settings.aiServerToken().isEmpty())
        m_authenticated.insert(socket);

    connect(socket, &QWebSocket::textMessageReceived, this,
            &AiController::onTextMessageReceived);
    connect(socket, &QWebSocket::disconnected, this, &AiController::onSocketDisconnected);
}

void AiController::onTextMessageReceived(const QString &message)
{
    auto *client = qobject_cast<QWebSocket *>(sender());
    if (!client)
        return;

    QJsonParseError parseError;
    QJsonDocument doc = QJsonDocument::fromJson(message.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        sendError(client, -1, QStringLiteral("Invalid JSON: ") + parseError.errorString());
        return;
    }

    QJsonObject cmd = doc.object();
    int id = cmd.value("id").toInt(-1);
    QString method = cmd.value("method").toString();

    // Handle authentication
    if (method == "auth") {
        QString token = cmd.value("params").toObject().value("token").toString();
        if (token == Settings.aiServerToken()) {
            m_authenticated.insert(client);
            sendResponse(client, id, {{"status", "authenticated"}});
        } else {
            sendError(client, id, "Invalid token");
        }
        return;
    }

    // Reject unauthenticated clients
    if (!m_authenticated.contains(client)) {
        sendError(client, id, "Not authenticated. Send {\"method\":\"auth\",\"params\":{\"token\":\"...\"}} first.");
        return;
    }

    handleCommand(cmd, client);
}

void AiController::onSocketDisconnected()
{
    auto *client = qobject_cast<QWebSocket *>(sender());
    if (!client)
        return;

    LOG_INFO() << "AI controller: client disconnected";
    m_clients.removeAll(client);
    m_authenticated.remove(client);
    client->deleteLater();
}

void AiController::handleCommand(const QJsonObject &cmd, QWebSocket *client)
{
    int id = cmd.value("id").toInt(-1);
    QString method = cmd.value("method").toString();
    QJsonObject params = cmd.value("params").toObject();

    QJsonObject result;

    // State queries
    if (method == "project.getState")
        result = queryProject();
    else if (method == "timeline.getState")
        result = queryTimeline();
    else if (method == "timeline.getSelection")
        result = querySelection();
    else if (method == "clip.getFilters")
        result = queryClipFilters(params["trackIndex"].toInt(), params["clipIndex"].toInt());
    else if (method == "markers.getAll")
        result = queryMarkers();
    else if (method == "subtitles.getAll")
        result = querySubtitles();
    else if (method == "playlist.getAll")
        result = queryPlaylist();
    else if (method == "filters.getAvailable")
        result = queryAvailableFilters();
    else if (method == "actions.list")
        result = queryActions();
    // Editing commands
    else if (method == "timeline.appendClip")
        result = cmdAppendClip(params);
    else if (method == "timeline.insertClip")
        result = cmdInsertClip(params);
    else if (method == "timeline.overwriteClip")
        result = cmdOverwriteClip(params);
    else if (method == "timeline.removeClip")
        result = cmdRemoveClip(params);
    else if (method == "timeline.liftClip")
        result = cmdLiftClip(params);
    else if (method == "timeline.splitClip")
        result = cmdSplitClip(params);
    else if (method == "timeline.moveClip")
        result = cmdMoveClip(params);
    else if (method == "timeline.trimClipIn")
        result = cmdTrimClipIn(params);
    else if (method == "timeline.trimClipOut")
        result = cmdTrimClipOut(params);
    else if (method == "timeline.fadeIn")
        result = cmdFadeIn(params);
    else if (method == "timeline.fadeOut")
        result = cmdFadeOut(params);
    else if (method == "timeline.addTrack")
        result = cmdAddTrack(params);
    else if (method == "timeline.removeTrack")
        result = cmdRemoveTrack(params);
    else if (method == "timeline.muteTrack")
        result = cmdMuteTrack(params);
    else if (method == "timeline.hideTrack")
        result = cmdHideTrack(params);
    else if (method == "timeline.lockTrack")
        result = cmdLockTrack(params);
    else if (method == "filter.add")
        result = cmdAddFilter(params);
    else if (method == "filter.remove")
        result = cmdRemoveFilter(params);
    else if (method == "filter.setParam")
        result = cmdSetFilterParam(params);
    else if (method == "marker.add")
        result = cmdAddMarker(params);
    else if (method == "marker.remove")
        result = cmdRemoveMarker(params);
    else if (method == "actions.trigger")
        result = cmdTriggerAction(params);
    else if (method == "player.seek")
        result = cmdSeek(params);
    else if (method == "edit.undo")
        result = cmdUndo(params);
    else if (method == "edit.redo")
        result = cmdRedo(params);
    else if (method == "project.open")
        result = cmdOpen(params);
    else if (method == "project.save")
        result = cmdSave(params);
    // Vision / audio analysis
    else if (method == "player.captureFrame")
        result = cmdCaptureFrame(params);
    else if (method == "player.captureFrames")
        result = cmdCaptureFrames(params);
    else if (method == "audio.getLevels")
        result = cmdGetAudioLevels(params);
    else {
        sendError(client, id, QStringLiteral("Unknown method: ") + method);
        return;
    }

    if (result.contains("error")) {
        sendError(client, id, result["error"].toString());
    } else {
        sendResponse(client, id, result);
    }
}

void AiController::sendResponse(QWebSocket *client, int id, const QJsonObject &result)
{
    QJsonObject response;
    response["id"] = id;
    response["result"] = result;
    client->sendTextMessage(QString::fromUtf8(QJsonDocument(response).toJson(QJsonDocument::Compact)));
}

void AiController::sendError(QWebSocket *client, int id, const QString &error)
{
    QJsonObject response;
    response["id"] = id;
    QJsonObject errorObj;
    errorObj["message"] = error;
    response["error"] = errorObj;
    client->sendTextMessage(QString::fromUtf8(QJsonDocument(response).toJson(QJsonDocument::Compact)));
}

void AiController::broadcastEvent(const QString &event, const QJsonObject &data)
{
    if (m_clients.isEmpty())
        return;

    QJsonObject message;
    message["event"] = event;
    message["data"] = data;
    QString text = QString::fromUtf8(QJsonDocument(message).toJson(QJsonDocument::Compact));

    for (auto *client : m_clients) {
        if (m_authenticated.contains(client))
            client->sendTextMessage(text);
    }
}

// ---- State Queries ----

QJsonObject AiController::queryProject()
{
    QJsonObject result;
    result["fileName"] = MAIN.fileName();
    result["isModified"] = MAIN.isWindowModified();

    auto &profile = MLT.profile();
    QJsonObject profileObj;
    profileObj["width"] = profile.width();
    profileObj["height"] = profile.height();
    profileObj["fps"] = profile.fps();
    profileObj["colorspace"] = profile.colorspace();
    profileObj["progressive"] = static_cast<bool>(profile.progressive());
    profileObj["sampleAspectNum"] = profile.sample_aspect_num();
    profileObj["sampleAspectDen"] = profile.sample_aspect_den();
    profileObj["displayAspectNum"] = profile.display_aspect_num();
    profileObj["displayAspectDen"] = profile.display_aspect_den();
    result["profile"] = profileObj;

    return result;
}

QJsonObject AiController::queryTimeline()
{
    auto *model = MAIN.timelineDock()->model();
    QJsonArray tracks;
    for (int t = 0; t < model->rowCount(); t++) {
        QModelIndex trackIdx = model->index(t, 0);
        QJsonObject track;
        track["index"] = t;
        track["name"] = model->data(trackIdx, MultitrackModel::NameRole).toString();
        track["isMuted"] = model->data(trackIdx, MultitrackModel::IsMuteRole).toBool();
        track["isHidden"] = model->data(trackIdx, MultitrackModel::IsHiddenRole).toBool();
        track["isLocked"] = model->data(trackIdx, MultitrackModel::IsLockedRole).toBool();
        track["isAudio"] = model->data(trackIdx, MultitrackModel::IsAudioRole).toBool();

        QJsonArray clips;
        for (int c = 0; c < model->rowCount(trackIdx); c++) {
            QModelIndex clipIdx = model->index(c, 0, trackIdx);
            QJsonObject clip;
            clip["index"] = c;
            clip["name"] = model->data(clipIdx, MultitrackModel::NameRole).toString();
            clip["resource"] = model->data(clipIdx, MultitrackModel::ResourceRole).toString();
            clip["start"] = model->data(clipIdx, MultitrackModel::StartRole).toInt();
            clip["duration"] = model->data(clipIdx, MultitrackModel::DurationRole).toInt();
            clip["inPoint"] = model->data(clipIdx, MultitrackModel::InPointRole).toInt();
            clip["outPoint"] = model->data(clipIdx, MultitrackModel::OutPointRole).toInt();
            clip["isBlank"] = model->data(clipIdx, MultitrackModel::IsBlankRole).toBool();
            clip["isTransition"] = model->data(clipIdx, MultitrackModel::IsTransitionRole).toBool();
            clip["isFiltered"] = model->data(clipIdx, MultitrackModel::IsFilteredRole).toBool();
            clip["speed"] = model->data(clipIdx, MultitrackModel::SpeedRole).toDouble();
            clip["fadeIn"] = model->data(clipIdx, MultitrackModel::FadeInRole).toInt();
            clip["fadeOut"] = model->data(clipIdx, MultitrackModel::FadeOutRole).toInt();
            clip["group"] = model->data(clipIdx, MultitrackModel::GroupRole).toInt();
            clips.append(clip);
        }
        track["clips"] = clips;
        tracks.append(track);
    }

    QJsonObject result;
    result["tracks"] = tracks;
    result["position"] = MAIN.timelineDock()->position();
    result["currentTrack"] = MAIN.timelineDock()->currentTrack();
    return result;
}

QJsonObject AiController::querySelection()
{
    QJsonObject result;
    auto selection = MAIN.timelineDock()->selection();
    QJsonArray selArray;
    for (const auto &pt : selection) {
        QJsonObject sel;
        sel["trackIndex"] = pt.y();
        sel["clipIndex"] = pt.x();
        selArray.append(sel);
    }
    result["selection"] = selArray;
    result["position"] = MAIN.timelineDock()->position();
    result["currentTrack"] = MAIN.timelineDock()->currentTrack();
    return result;
}

QJsonObject AiController::queryClipFilters(int trackIndex, int clipIndex)
{
    QJsonObject result;
    auto *model = MAIN.timelineDock()->model();

    // Get the clip's producer via the multitrack
    auto *producer = MAIN.multitrack();
    if (!producer || !producer->is_valid()) {
        result["error"] = "No multitrack";
        return result;
    }
    Mlt::Multitrack multitrack(*producer);

    int mltIndex = MAIN.mltIndexForTrack(trackIndex);
    QScopedPointer<Mlt::Producer> trackProducer(multitrack.track(mltIndex));
    if (!trackProducer || !trackProducer->is_valid()) {
        result["error"] = "Invalid track";
        return result;
    }

    Mlt::Playlist playlist(*trackProducer);
    if (!playlist.is_valid() || clipIndex < 0 || clipIndex >= playlist.count()) {
        result["error"] = "Invalid clip index";
        return result;
    }

    QScopedPointer<Mlt::Producer> clip(playlist.get_clip(clipIndex));
    if (!clip || !clip->is_valid()) {
        result["error"] = "Invalid clip";
        return result;
    }

    QJsonArray filters;
    int filterCount = clip->filter_count();
    for (int i = 0; i < filterCount; i++) {
        QScopedPointer<Mlt::Filter> filter(clip->filter(i));
        if (!filter || !filter->is_valid())
            continue;

        QJsonObject f;
        f["index"] = i;
        f["service"] = QString::fromUtf8(filter->get("mlt_service"));
        f["name"] = QString::fromUtf8(filter->get("shotcut:filter"));
        f["disabled"] = filter->get_int("disable");

        // Include all properties
        QJsonObject props;
        for (int p = 0; p < filter->count(); p++) {
            QString name = QString::fromUtf8(filter->get_name(p));
            props[name] = QString::fromUtf8(filter->get(p));
        }
        f["properties"] = props;
        filters.append(f);
    }

    result["filters"] = filters;
    return result;
}

QJsonObject AiController::queryMarkers()
{
    auto *markersModel = MAIN.timelineDock()->markersModel();
    QJsonArray markers;
    auto allMarkers = markersModel->getMarkers();
    for (int i = 0; i < allMarkers.size(); i++) {
        const auto &m = allMarkers[i];
        QJsonObject marker;
        marker["index"] = i;
        marker["text"] = m.text;
        marker["start"] = m.start;
        marker["end"] = m.end;
        marker["color"] = m.color.name();
        markers.append(marker);
    }
    QJsonObject result;
    result["markers"] = markers;
    return result;
}

QJsonObject AiController::querySubtitles()
{
    auto *subtitlesModel = MAIN.timelineDock()->subtitlesModel();
    QJsonObject result;

    if (!subtitlesModel->isValid()) {
        result["tracks"] = QJsonArray();
        return result;
    }

    QJsonArray tracks;
    auto trackList = subtitlesModel->getTracks();
    for (int t = 0; t < trackList.size(); t++) {
        QJsonObject track;
        track["index"] = t;
        track["name"] = trackList[t].name;
        track["lang"] = trackList[t].lang;

        QJsonArray items;
        int count = subtitlesModel->itemCount(t);
        for (int i = 0; i < count; i++) {
            const auto &sub = subtitlesModel->getItem(t, i);
            QJsonObject item;
            item["index"] = i;
            item["text"] = QString::fromStdString(sub.text);
            item["start"] = static_cast<qint64>(sub.start);
            item["end"] = static_cast<qint64>(sub.end);
            items.append(item);
        }
        track["items"] = items;
        tracks.append(track);
    }
    result["tracks"] = tracks;
    return result;
}

QJsonObject AiController::queryPlaylist()
{
    auto *playlistModel = MAIN.playlistDock()->model();
    QJsonArray items;
    auto *playlist = playlistModel->playlist();

    if (playlist) {
        for (int i = 0; i < playlist->count(); i++) {
            QScopedPointer<Mlt::ClipInfo> info(playlist->clip_info(i));
            if (!info)
                continue;
            QJsonObject item;
            item["index"] = i;
            item["resource"] = QString::fromUtf8(info->resource);
            item["start"] = info->start;
            item["duration"] = info->frame_count;
            item["inPoint"] = info->frame_in;
            item["outPoint"] = info->frame_out;
            items.append(item);
        }
    }

    QJsonObject result;
    result["items"] = items;
    return result;
}

QJsonObject AiController::queryAvailableFilters()
{
    auto *metadataModel = MAIN.filterController()->metadataModel();
    QJsonArray filters;
    for (int i = 0; i < metadataModel->rowCount(); i++) {
        QModelIndex idx = metadataModel->index(i, 0);
        QJsonObject f;
        f["name"] = metadataModel->data(idx, MetadataModel::NameRole).toString();
        f["service"] = metadataModel->data(idx, MetadataModel::ServiceRole).toString();
        f["isAudio"] = metadataModel->data(idx, MetadataModel::IsAudioRole).toBool();
        filters.append(f);
    }
    QJsonObject result;
    result["filters"] = filters;
    return result;
}

QJsonObject AiController::queryActions()
{
    auto keys = Actions.keys();
    QJsonArray actions;
    for (const auto &key : keys) {
        QAction *action = Actions[key];
        if (!action)
            continue;
        QJsonObject a;
        a["name"] = key;
        a["text"] = action->text().remove('&');
        a["enabled"] = action->isEnabled();
        a["checkable"] = action->isCheckable();
        if (action->isCheckable())
            a["checked"] = action->isChecked();
        actions.append(a);
    }
    QJsonObject result;
    result["actions"] = actions;
    return result;
}

// ---- Editing Commands ----

QJsonObject AiController::cmdAppendClip(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    QString xml = params["xml"].toString();

    if (xml.isEmpty()) {
        QString resource = params["resource"].toString();
        if (resource.isEmpty())
            return {{"error", "Either 'xml' or 'resource' required"}};
        Mlt::Producer producer(MLT.profile(), resource.toUtf8().constData());
        if (!producer.is_valid())
            return {{"error", "Invalid resource"}};
        xml = MLT.XML(&producer);
    }

    MAIN.undoStack()->push(
        new Timeline::AppendCommand(*MAIN.timelineDock()->model(), trackIndex, xml));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdInsertClip(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    int position = params["position"].toInt();
    QString xml = params["xml"].toString();

    if (xml.isEmpty())
        return {{"error", "'xml' required"}};

    MAIN.undoStack()->push(new Timeline::InsertCommand(*MAIN.timelineDock()->model(),
                                                       *MAIN.timelineDock()->markersModel(),
                                                       trackIndex, position, xml));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdOverwriteClip(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    int position = params["position"].toInt();
    QString xml = params["xml"].toString();

    if (xml.isEmpty())
        return {{"error", "'xml' required"}};

    MAIN.undoStack()->push(
        new Timeline::OverwriteCommand(*MAIN.timelineDock()->model(), trackIndex, position, xml));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdRemoveClip(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    int clipIndex = params["clipIndex"].toInt();

    MAIN.undoStack()->push(new Timeline::RemoveCommand(*MAIN.timelineDock()->model(),
                                                       *MAIN.timelineDock()->markersModel(),
                                                       trackIndex, clipIndex));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdLiftClip(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    int clipIndex = params["clipIndex"].toInt();

    MAIN.undoStack()->push(
        new Timeline::LiftCommand(*MAIN.timelineDock()->model(), trackIndex, clipIndex));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdSplitClip(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    int clipIndex = params["clipIndex"].toInt();
    int position = params["position"].toInt();

    std::vector<int> trackIndices = {trackIndex};
    std::vector<int> clipIndices = {clipIndex};

    MAIN.undoStack()->push(
        new Timeline::SplitCommand(*MAIN.timelineDock()->model(), trackIndices, clipIndices,
                                   position));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdMoveClip(const QJsonObject &params)
{
    int fromTrack = params["fromTrack"].toInt();
    int toTrack = params["toTrack"].toInt();
    int clipIndex = params["clipIndex"].toInt();
    int position = params["position"].toInt();

    auto *cmd = new Timeline::MoveClipCommand(*MAIN.timelineDock(), toTrack - fromTrack, position,
                                              false);
    cmd->addClip(fromTrack, clipIndex);
    MAIN.undoStack()->push(cmd);
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdTrimClipIn(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    int clipIndex = params["clipIndex"].toInt();
    int delta = params["delta"].toInt();

    MAIN.undoStack()->push(new Timeline::TrimClipInCommand(*MAIN.timelineDock()->model(),
                                                           *MAIN.timelineDock()->markersModel(),
                                                           trackIndex, clipIndex, delta, false));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdTrimClipOut(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    int clipIndex = params["clipIndex"].toInt();
    int delta = params["delta"].toInt();

    MAIN.undoStack()->push(new Timeline::TrimClipOutCommand(*MAIN.timelineDock()->model(),
                                                            *MAIN.timelineDock()->markersModel(),
                                                            trackIndex, clipIndex, delta, false));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdFadeIn(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    int clipIndex = params["clipIndex"].toInt();
    int duration = params["duration"].toInt();

    MAIN.undoStack()->push(
        new Timeline::FadeInCommand(*MAIN.timelineDock()->model(), trackIndex, clipIndex,
                                    duration));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdFadeOut(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    int clipIndex = params["clipIndex"].toInt();
    int duration = params["duration"].toInt();

    MAIN.undoStack()->push(
        new Timeline::FadeOutCommand(*MAIN.timelineDock()->model(), trackIndex, clipIndex,
                                     duration));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdAddTrack(const QJsonObject &params)
{
    bool isVideo = params["isVideo"].toBool(true);
    MAIN.undoStack()->push(new Timeline::AddTrackCommand(*MAIN.timelineDock()->model(), isVideo));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdRemoveTrack(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    MAIN.undoStack()->push(
        new Timeline::RemoveTrackCommand(*MAIN.timelineDock()->model(), trackIndex));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdMuteTrack(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    MAIN.undoStack()->push(
        new Timeline::MuteTrackCommand(*MAIN.timelineDock()->model(), trackIndex));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdHideTrack(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    MAIN.undoStack()->push(
        new Timeline::HideTrackCommand(*MAIN.timelineDock()->model(), trackIndex));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdLockTrack(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    bool locked = params["locked"].toBool(true);
    MAIN.undoStack()->push(
        new Timeline::LockTrackCommand(*MAIN.timelineDock()->model(), trackIndex, locked));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdAddFilter(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    int clipIndex = params["clipIndex"].toInt();
    QString mltService = params["mltService"].toString();

    if (mltService.isEmpty())
        return {{"error", "'mltService' required"}};

    // Get the clip's producer
    auto *mtProducer = MAIN.multitrack();
    if (!mtProducer || !mtProducer->is_valid())
        return {{"error", "No multitrack"}};
    Mlt::Multitrack multitrack(*mtProducer);

    int mltIndex = MAIN.mltIndexForTrack(trackIndex);
    QScopedPointer<Mlt::Producer> trackProducer(multitrack.track(mltIndex));
    if (!trackProducer || !trackProducer->is_valid())
        return {{"error", "Invalid track"}};

    Mlt::Playlist playlist(*trackProducer);
    if (!playlist.is_valid() || clipIndex < 0 || clipIndex >= playlist.count())
        return {{"error", "Invalid clip index"}};

    QScopedPointer<Mlt::Producer> clip(playlist.get_clip(clipIndex));
    if (!clip || !clip->is_valid())
        return {{"error", "Invalid clip"}};

    // Create the filter
    Mlt::Filter filter(MLT.profile(), mltService.toUtf8().constData());
    if (!filter.is_valid())
        return {{"error", "Invalid filter service: " + mltService}};

    // Use the AttachedFiltersModel for proper undo support
    auto *attachedModel = MAIN.filterController()->attachedModel();
    Mlt::Service service(filter);
    MAIN.undoStack()->push(
        new Filter::AddCommand(*attachedModel, mltService, service, attachedModel->rowCount()));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdRemoveFilter(const QJsonObject &params)
{
    int filterIndex = params["filterIndex"].toInt();

    auto *attachedModel = MAIN.filterController()->attachedModel();
    if (filterIndex < 0 || filterIndex >= attachedModel->rowCount())
        return {{"error", "Invalid filter index"}};

    Mlt::Service *service = attachedModel->getService(filterIndex);
    if (!service)
        return {{"error", "Filter not found"}};

    MAIN.undoStack()->push(
        new Filter::RemoveCommand(*attachedModel, QString(), *service, filterIndex));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdSetFilterParam(const QJsonObject &params)
{
    int trackIndex = params["trackIndex"].toInt();
    int clipIndex = params["clipIndex"].toInt();
    int filterIndex = params["filterIndex"].toInt();
    QString name = params["name"].toString();
    QString value = params["value"].toString();

    if (name.isEmpty())
        return {{"error", "'name' required"}};

    // Get the clip's producer
    auto *mtProducer2 = MAIN.multitrack();
    if (!mtProducer2 || !mtProducer2->is_valid())
        return {{"error", "No multitrack"}};
    Mlt::Multitrack multitrack(*mtProducer2);

    int mltIndex = MAIN.mltIndexForTrack(trackIndex);
    QScopedPointer<Mlt::Producer> trackProducer(multitrack.track(mltIndex));
    if (!trackProducer || !trackProducer->is_valid())
        return {{"error", "Invalid track"}};

    Mlt::Playlist playlist(*trackProducer);
    if (!playlist.is_valid() || clipIndex < 0 || clipIndex >= playlist.count())
        return {{"error", "Invalid clip index"}};

    QScopedPointer<Mlt::Producer> clip(playlist.get_clip(clipIndex));
    if (!clip || !clip->is_valid())
        return {{"error", "Invalid clip"}};

    QScopedPointer<Mlt::Filter> filter(clip->filter(filterIndex));
    if (!filter || !filter->is_valid())
        return {{"error", "Invalid filter index"}};

    filter->set(name.toUtf8().constData(), value.toUtf8().constData());
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdAddMarker(const QJsonObject &params)
{
    auto *markersModel = MAIN.timelineDock()->markersModel();
    Markers::Marker marker;
    marker.text = params["text"].toString();
    marker.start = params["start"].toInt();
    marker.end = params["end"].toInt(marker.start);
    marker.color = QColor(params["color"].toString("#0000ff"));

    auto allMarkers = markersModel->getMarkers();
    int index = allMarkers.size();

    MAIN.undoStack()->push(new Markers::AppendCommand(*markersModel, marker, index));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdRemoveMarker(const QJsonObject &params)
{
    int markerIndex = params["markerIndex"].toInt();
    auto *markersModel = MAIN.timelineDock()->markersModel();
    auto marker = markersModel->getMarker(markerIndex);

    MAIN.undoStack()->push(new Markers::DeleteCommand(*markersModel, marker, markerIndex));
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdTriggerAction(const QJsonObject &params)
{
    QString name = params["name"].toString();
    if (name.isEmpty())
        return {{"error", "'name' required"}};

    QAction *action = Actions[name];
    if (!action)
        return {{"error", "Unknown action: " + name}};

    if (!action->isEnabled())
        return {{"error", "Action is disabled: " + name}};

    action->trigger();
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdSeek(const QJsonObject &params)
{
    int position = params["position"].toInt();
    MLT.seek(position);
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdUndo(const QJsonObject &params)
{
    Q_UNUSED(params)
    if (MAIN.undoStack()->canUndo()) {
        MAIN.undoStack()->undo();
        return {{"status", "ok"}};
    }
    return {{"error", "Nothing to undo"}};
}

QJsonObject AiController::cmdRedo(const QJsonObject &params)
{
    Q_UNUSED(params)
    if (MAIN.undoStack()->canRedo()) {
        MAIN.undoStack()->redo();
        return {{"status", "ok"}};
    }
    return {{"error", "Nothing to redo"}};
}

QJsonObject AiController::cmdOpen(const QJsonObject &params)
{
    QString url = params["url"].toString();
    if (url.isEmpty())
        return {{"error", "'url' required"}};

    MAIN.open(url);
    return {{"status", "ok"}};
}

QJsonObject AiController::cmdSave(const QJsonObject &params)
{
    QString filename = params["filename"].toString();
    if (filename.isEmpty())
        filename = MAIN.fileName();

    if (filename.isEmpty())
        return {{"error", "No filename specified and no current project file"}};

    if (MAIN.saveXML(filename))
        return {{"status", "ok"}};
    else
        return {{"error", "Failed to save"}};
}

// ---- Vision / Audio Analysis ----

QJsonObject AiController::cmdCaptureFrame(const QJsonObject &params)
{
    QString source = params["source"].toString("timeline");
    Mlt::Producer *sourceProducer = nullptr;

    if (source == "source") {
        sourceProducer = MLT.producer();
    } else {
        sourceProducer = MAIN.multitrack();
    }

    if (!sourceProducer || !sourceProducer->is_valid())
        return {{"error", "No producer available"}};

    int position = params["position"].toInt(-1);
    if (position < 0)
        position = sourceProducer->position();

    int width = qBound(160, params["width"].toInt(640), 1920);
    int height = qBound(90, params["height"].toInt(360), 1080);
    int quality = qBound(1, params["quality"].toInt(75), 100);

    // Create independent temp producer from XML to avoid disturbing playback
    QString xml = MLT.XML(sourceProducer);
    if (xml.isEmpty())
        return {{"error", "Failed to serialize producer"}};

    Mlt::Producer tempProducer(MLT.profile(), "xml-string", xml.toUtf8().constData());
    if (!tempProducer.is_valid())
        return {{"error", "Failed to create temp producer"}};

    // Attach scaling/conversion filters (same pattern as thumbnailprovider.cpp)
    Mlt::Filter scaler(MLT.profile(), "swscale");
    Mlt::Filter padder(MLT.profile(), "resize");
    Mlt::Filter converter(MLT.profile(), "avcolor_space");
    tempProducer.attach(scaler);
    tempProducer.attach(padder);
    tempProducer.attach(converter);

    QImage image = MLT.image(tempProducer, position, width, height);
    if (image.isNull())
        return {{"error", "Failed to capture frame"}};

    // Encode to JPEG and base64
    QByteArray imageData;
    QBuffer buffer(&imageData);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "JPEG", quality);
    buffer.close();

    QJsonObject result;
    result["position"] = position;
    result["width"] = image.width();
    result["height"] = image.height();
    result["format"] = QStringLiteral("jpeg");
    result["data"] = QString::fromLatin1(imageData.toBase64());
    result["sizeBytes"] = imageData.size();
    return result;
}

QJsonObject AiController::cmdCaptureFrames(const QJsonObject &params)
{
    QJsonArray positions = params["positions"].toArray();
    if (positions.isEmpty())
        return {{"error", "'positions' array required"}};
    if (positions.size() > 100)
        return {{"error", "Maximum 100 frames per request"}};

    QString source = params["source"].toString("timeline");
    Mlt::Producer *sourceProducer = nullptr;

    if (source == "source") {
        sourceProducer = MLT.producer();
    } else {
        sourceProducer = MAIN.multitrack();
    }

    if (!sourceProducer || !sourceProducer->is_valid())
        return {{"error", "No producer available"}};

    int width = qBound(160, params["width"].toInt(640), 1920);
    int height = qBound(90, params["height"].toInt(360), 1080);
    int quality = qBound(1, params["quality"].toInt(75), 100);

    // Create independent temp producer once, reuse for all seeks
    QString xml = MLT.XML(sourceProducer);
    if (xml.isEmpty())
        return {{"error", "Failed to serialize producer"}};

    Mlt::Producer tempProducer(MLT.profile(), "xml-string", xml.toUtf8().constData());
    if (!tempProducer.is_valid())
        return {{"error", "Failed to create temp producer"}};

    Mlt::Filter scaler(MLT.profile(), "swscale");
    Mlt::Filter padder(MLT.profile(), "resize");
    Mlt::Filter converter(MLT.profile(), "avcolor_space");
    tempProducer.attach(scaler);
    tempProducer.attach(padder);
    tempProducer.attach(converter);

    QJsonArray frames;
    for (const auto &posVal : positions) {
        int pos = posVal.toInt();
        QImage image = MLT.image(tempProducer, pos, width, height);
        if (image.isNull())
            continue;

        QByteArray imageData;
        QBuffer buffer(&imageData);
        buffer.open(QIODevice::WriteOnly);
        image.save(&buffer, "JPEG", quality);
        buffer.close();

        QJsonObject frame;
        frame["position"] = pos;
        frame["data"] = QString::fromLatin1(imageData.toBase64());
        frame["sizeBytes"] = imageData.size();
        frames.append(frame);
    }

    QJsonObject result;
    result["frames"] = frames;
    result["width"] = width;
    result["height"] = height;
    result["format"] = QStringLiteral("jpeg");
    return result;
}

QJsonObject AiController::cmdGetAudioLevels(const QJsonObject &params)
{
    Mlt::Producer *sourceProducer = MAIN.multitrack();
    if (!sourceProducer || !sourceProducer->is_valid()) {
        sourceProducer = MLT.producer();
    }
    if (!sourceProducer || !sourceProducer->is_valid())
        return {{"error", "No producer available"}};

    int start = params["start"].toInt(0);
    int end = params["end"].toInt(-1);
    int step = qMax(1, params["step"].toInt(1));

    if (end < 0)
        end = sourceProducer->get_length() - 1;

    // Safety limit
    int sampleCount = (end - start) / step + 1;
    if (sampleCount > 5000)
        return {{"error", QString("Too many samples (%1). Max 5000. Increase 'step' or narrow range.").arg(sampleCount)}};

    // Create temp producer with audio filters (same pattern as audiolevelstask.cpp)
    QString service = QString::fromUtf8(sourceProducer->get("mlt_service"));
    if (service == "avformat-novalidate")
        service = "avformat";
    else if (service.startsWith("xml"))
        service = "xml-nogl";

    Mlt::Producer tempProducer(MLT.profile(), service.toUtf8().constData(),
                               sourceProducer->get("resource"));
    if (!tempProducer.is_valid()) {
        // Fallback: try xml-string approach
        QString xml = MLT.XML(sourceProducer);
        if (xml.isEmpty())
            return {{"error", "Failed to create audio producer"}};
        tempProducer = Mlt::Producer(MLT.profile(), "xml-string", xml.toUtf8().constData());
        if (!tempProducer.is_valid())
            return {{"error", "Failed to create audio producer from XML"}};
    }

    Mlt::Filter channels(MLT.profile(), "audiochannels");
    Mlt::Filter converter(MLT.profile(), "audioconvert");
    Mlt::Filter levels(MLT.profile(), "audiolevel");
    tempProducer.attach(channels);
    tempProducer.attach(converter);
    tempProducer.attach(levels);
    tempProducer.set("video_index", -1);

    QJsonArray levelsArray;
    for (int pos = start; pos <= end; pos += step) {
        tempProducer.seek(pos);
        QScopedPointer<Mlt::Frame> frame(tempProducer.get_frame());
        if (!frame || !frame->is_valid())
            continue;

        // Must get audio to trigger the audiolevel filter
        mlt_audio_format format = mlt_audio_s16;
        int freq = 48000;
        int audioChannels = 2;
        int samples = mlt_audio_calculate_frame_samples(MLT.profile().fps(), freq, pos);
        frame->get_audio(format, freq, audioChannels, samples);

        double level0 = frame->get_double("meta.media.audio_level.0");
        double level1 = frame->get_double("meta.media.audio_level.1");

        QJsonObject entry;
        entry["frame"] = pos;
        entry["level0"] = level0;
        entry["level1"] = level1;
        levelsArray.append(entry);
    }

    QJsonObject result;
    result["levels"] = levelsArray;
    result["fps"] = MLT.profile().fps();
    return result;
}
