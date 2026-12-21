#include "pad_http_api.h"
#include "alarm_uplink_engine.h"
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QVariant>
#include <QTemporaryDir>
#include <QImageReader>
#include <QBuffer>
#include "pad_request_cache.h"
#include "construction_session.h"

namespace pad {
namespace {
QString publishPhoto(const HttpApiContext &ctx, const QString &path, const QString &key)
{
    const QFileInfo src(path);
    if (!src.isFile() || ctx.mediaRootDir.isEmpty() || ctx.mediaBaseUrl.isEmpty()) return {};
    const QString ext = src.suffix().toLower();
    if (ext != "jpg" && ext != "jpeg" && ext != "png" && ext != "webp") return {};
    const QDir root(ctx.mediaRootDir);
    if (!root.mkpath("count-evidence")) return {};
    const QString dest = root.filePath("count-evidence/" + key + "." + ext);
    if (!QFileInfo::exists(dest) && !QFile::copy(src.absoluteFilePath(), dest)) return {};
    return uplink::mediaUrlFor(ctx.mediaBaseUrl,ctx.mediaRootDir,dest);
}

QSqlDatabase countDatabase(const HttpApiContext &ctx)
{
    const QString name="pad-count-history";
    auto db=QSqlDatabase::contains(name) ? QSqlDatabase::database(name,false)
                                         : QSqlDatabase::addDatabase("QSQLITE",name);
    if (db.databaseName()!=ctx.countDbPath) {
        db.close();
        db.setDatabaseName(ctx.countDbPath);
        db.setConnectOptions("QSQLITE_OPEN_READONLY");
    }
    return db;
}

QJsonObject countRecord(const QSqlQuery &q, const HttpApiContext &ctx, const QString &plan)
{
    const QString id=QString("CNT-%1").arg(q.value(0).toLongLong(),16,10,QChar('0'));
        const qint64 ms=q.value(3).toLongLong();
        const QString timestamp=QDateTime::fromMSecsSinceEpoch(ms).toOffsetFromUtc(8*3600).toString(Qt::ISODateWithMs);
        QJsonArray photos, details;
        int index=0,total=0;
        const auto meta=QJsonDocument::fromJson(q.value(6).toByteArray()).object();
        const auto paths=meta.isEmpty() ? QJsonDocument::fromJson(q.value(4).toByteArray()).array() : meta.value("paths").toArray();
        for(const auto &entry : paths) {
            const auto url=publishPhoto(ctx,entry.toString(),id+"-photo-"+QString::number(++index));
            if (!url.isEmpty()) photos.append(url);
        }
        const bool person=q.value(1).toString()=="PERSON";
        for(const auto &entry : QJsonDocument::fromJson(q.value(5).toByteArray()).array()) {
            auto item=entry.toObject();
            if(person) {
                item["faceUrl"]=publishPhoto(ctx,item.take("path").toString(),id+"-face-"+QString::number(++index));
                ++total;
            } else total+=item.value("count").toInt();
            details.append(item);
        }
        QJsonObject record{{"countId",id},{"requestId",QJsonValue::Null},{"taskId",plan},{"type",q.value(1).toString()},
          {"phase",q.value(2).toString()},{"count",total},{"photoUrls",photos},{"source","EDGE"},
          {"operatorId",""},{"operatorName","边缘设备"},{"capturedAt",timestamp},{"updatedAt",timestamp},{"updatedAtMs",ms}};
        if (!meta.isEmpty()) {
            for (const QString &field : QStringList{"requestId","source","operatorId","operatorName","capturedAt"})
                if (meta.contains(field)) record[field]=meta.value(field);
            if (!meta.contains("operatorName")) record.remove("operatorName");
        }
        record[person?"faces":"items"]=details;
    return record;
}

padhttp::Reply history(const padhttp::Request &req, const HttpApiContext &ctx)
{
    const QString plan = req.queryValue("taskId").trimmed();
    if (plan.isEmpty()) return padhttp::replyBadRequest("缺少施工计划", "taskId");
    const QString type=req.queryValue("type"), phase=req.queryValue("phase");
    bool validSince=true, validLimit=true;
    const qint64 since=req.query.contains("since") ? req.queryValue("since").toLongLong(&validSince) : 0;
    const int limit=req.query.contains("limit") ? req.queryValue("limit").toInt(&validLimit) : 200;
    if (!validSince || !validLimit || since<0 || limit<1 || limit>500 ||
        (!type.isEmpty() && type!="PERSON" && type!="TOOL") ||
        (!phase.isEmpty() && phase!="BEFORE" && phase!="AFTER"))
        return padhttp::replyError(400,4001,"清点查询参数无效",{});
    auto db=countDatabase(ctx);
    if (ctx.countDbPath.isEmpty() || (!db.isOpen() && !db.open()))
        return padhttp::replyError(503,3003,"清点库不可用",{});
    QString sql="SELECT id,type,phase,updated_ms,photos,details,metadata FROM pad_count_history LEFT JOIN pad_count_origin ON history_id=id WHERE plan=:plan AND updated_ms>:since";
    if (!type.isEmpty()) sql+=" AND type=:type";
    if (!phase.isEmpty()) sql+=" AND phase=:phase";
    QSqlQuery q(db);
    q.prepare(sql+" ORDER BY updated_ms DESC,id DESC LIMIT :limit");
    q.bindValue(":plan",plan);
    q.bindValue(":since",since);
    q.bindValue(":limit",limit);
    if (!type.isEmpty()) q.bindValue(":type",type);
    if (!phase.isEmpty()) q.bindValue(":phase",phase);
    if (!q.exec()) return padhttp::replyError(503,3003,"清点查询失败",{});
    QJsonArray records;
    while(q.next()) {
        records.append(countRecord(q,ctx,plan));
    }
    return padhttp::replyOk(QJsonObject{{"items",records},{"nextCursor",QJsonValue::Null}});
}
padhttp::Reply upload(const padhttp::Request &req,const HttpApiContext &ctx,bool person)
{
    auto invalid=[](const QString &reason){return padhttp::replyError(400,4001,reason,{});};
    QJsonObject meta;
    QList<QByteArray> photos;
    for (const auto &part : req.parts) {
        if (part.name=="payload") {
            if (!meta.isEmpty()) return invalid("重复 payload");
            meta=QJsonDocument::fromJson(part.data).object();
        } else if (part.name=="photos") photos.append(part.data);
    }
    const QString plan=meta.value("taskId").toString().trimmed();
    const QString phase=meta.value("phase").toString();
    const QString key=meta.value("requestId").toString().trimmed();
    if (key.isEmpty() || key.size()>64 || plan.isEmpty()) return invalid("缺少或无效的 requestId/taskId");
    auto db=countDatabase(ctx);
    if (!db.isOpen() && !db.open()) return padhttp::replyError(503,3003,"清点库不可用",{});
    auto findResult=[&]() -> QJsonObject {
        QSqlQuery q(db);
        q.prepare("SELECT id,type,phase,updated_ms,photos,details,metadata,plan FROM pad_count_history "
                  "JOIN pad_count_origin ON history_id=id WHERE request_id=?");
        q.addBindValue(key);
        if (q.exec() && q.next()) return countRecord(q,ctx,q.value(7).toString());
        return {};
    };
    const auto prior=findResult();
    if (!prior.isEmpty()) return padhttp::replyOk(prior);
    if (phase!="BEFORE" && phase!="AFTER") return invalid("phase 无效");
    if (meta.value("type").toString()!=(person?"PERSON":"TOOL") || meta.value("source")!="PAD" ||
        !QDateTime::fromString(meta.value("capturedAt").toString(),Qt::ISODate).isValid())
        return invalid("type/source/capturedAt 无效");
    if (photos.isEmpty() || photos.size()>9 || meta.value("photoCount").toInt(-1)!=photos.size())
        return invalid("照片数量不符");
    if (session::ConstructionSession::instance().snapshot().taskId!=plan)
        return invalid("计划与当前会话不符");
    if (!ctx.processCount || !ctx.countReady || !ctx.countReady(person) || ctx.mediaBaseUrl.isEmpty())
        return padhttp::replyError(503,3003,"识别或媒体服务未就绪",{});
    if (ctx.countAllowed && !ctx.countAllowed(plan,person,phase=="AFTER"))
        return invalid("当前阶段不允许清点、正在清点或该项已确认");
    QSqlQuery stage(db);
    stage.prepare("SELECT type,phase,local_task FROM pad_count_history LEFT JOIN pad_count_origin ON history_id=id WHERE plan=? ORDER BY updated_ms DESC,id DESC");
    stage.addBindValue(plan);
    if (!stage.exec()) return padhttp::replyError(503,3003,"阶段查询失败",{});
    int personBase=0,toolBase=0;
    bool hasAfter=false;
    while(stage.next()) {
        if (stage.value(1).toString()=="AFTER") hasAfter=true;
        else {
            int &baseline=stage.value(0).toString()=="PERSON"?personBase:toolBase;
            if (!baseline) baseline=stage.value(2).toInt();
        }
    }
    stage.finish();
    if ((phase=="BEFORE" && hasAfter) || (phase=="AFTER" && (!personBase || !toolBase)))
        return invalid("当前清点记录不满足阶段条件");
    QDir root(ctx.mediaRootDir);
    if (!root.mkpath("count-uploads")) return padhttp::replyError(503,3003,"照片目录不可用",{});
    QTemporaryDir dir(root.filePath("count-uploads/batch-XXXXXX"));
    if (!dir.isValid()) return padhttp::replyError(503,3003,"无法创建清点目录",{});
    QStringList paths, inferencePaths;
    for (auto &bytes : photos) {
        if (bytes.isEmpty() || bytes.size()>5*1024*1024) return invalid("单张照片大小无效");
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::ReadOnly);
        QImageReader image(&buffer);
        const auto format=image.format();
        const auto size=image.size();
        if ((format!="jpeg" && format!="png" && format!="webp") || !size.isValid()
            || qint64(size.width())*size.height()>40000000) return invalid("照片无法解码");
        const QImage decoded=image.read();
        if (decoded.isNull()) return invalid("照片无法解码");
        QFile file(dir.filePath(QString::number(paths.size()+1)+"."+QString::fromLatin1(format)));
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes)!=bytes.size() || !file.flush())
            return padhttp::replyError(503,3003,"保存照片失败",{});
        paths.append(file.fileName());
        if (format=="webp") {
            const QString png=dir.filePath(QString::number(paths.size())+"-inference.png");
            if (!decoded.save(png,"PNG")) return padhttp::replyError(503,3003,"无法转换识别图片",{});
            inferencePaths.append(png);
        } else inferencePaths.append(file.fileName());
    }
    meta["requestId"]=key;
    meta["paths"]=QJsonArray::fromStringList(paths);
    if (!ctx.processCount(meta,inferencePaths,person?personBase:toolBase))
        return padhttp::replyError(503,3003,"清点识别或保存失败",{});
    dir.setAutoRemove(false);
    const auto result=findResult();
    if (result.isEmpty()) return padhttp::replyError(503,3003,"清点结果读取失败",{});
    return padhttp::replyOk(result);
}

}
bool addCountPlans(const HttpApiContext &ctx,const QString &id,QMap<QString,QJsonObject> &rows)
{
    auto db = countDatabase(ctx);
    if (ctx.countDbPath.isEmpty() || (!db.isOpen() && !db.open())) return false;
    QSqlQuery q(db);
    q.prepare(id.isEmpty() ? "SELECT DISTINCT plan FROM pad_count_history WHERE plan<>''"
                           : "SELECT DISTINCT plan FROM pad_count_history WHERE plan=?");
    if (!id.isEmpty()) q.addBindValue(id);
    if (!q.exec()) return false;
    while (q.next()) {
        const auto task = q.value(0).toString();
        if (!rows.contains(task)) rows.insert(task,{{"taskId",task},{"status","IN_PROGRESS"}});
    }
    return !q.lastError().isValid();
}

bool archiveCounts(const HttpApiContext &ctx, const QString &task, QJsonArray *records)
{
    auto db = countDatabase(ctx);
    if (ctx.countDbPath.isEmpty() || (!db.isOpen() && !db.open())) return false;
    QSqlQuery q(db);
    q.prepare("SELECT id,type,phase,updated_ms,photos,details,metadata FROM pad_count_history "
              "LEFT JOIN pad_count_origin ON history_id=id WHERE plan=? ORDER BY updated_ms DESC,id DESC");
    q.addBindValue(task);
    if (!q.exec()) return false;
    while (q.next()) records->append(countRecord(q,ctx,task));
    return !q.lastError().isValid();
}

void registerCountRoutes(PadHttpServer *server,const HttpApiContext &ctx)
{
    server->addRoute("POST", "/api/tasks/{taskId}/checkout", [ctx](const padhttp::Request &req) {
        QJsonObject body;
        QString error;
        if (!req.isJsonContent() || !req.jsonBody(&body,&error))
            return padhttp::replyBadRequest("销点请求需要 JSON 对象",error);
        return checkoutTask(ctx.countDbPath,req.pathParam("taskId"),body);
    });
    server->addRoute("POST","/api/counts/person",[ctx](const padhttp::Request &req){return upload(req,ctx,true);});
    server->addRoute("POST","/api/counts/tools",[ctx](const padhttp::Request &req){return upload(req,ctx,false);});
    server->addRoute("GET","/api/counts",[ctx](const padhttp::Request &req){return history(req,ctx);});
}
}
