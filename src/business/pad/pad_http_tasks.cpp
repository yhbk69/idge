#include "pad_http_api.h"
#include "pad_wire.h"
#include "database_manager.h"
#include "alarm_dao.h"
#include <QJsonDocument>
#include <QJsonArray>
#include <QSqlQuery>
#include <QSqlError>
#include <QDateTime>
#include <QMap>
#include <QVariant>
#include <algorithm>

namespace pad {
namespace {
using namespace padhttp;

Reply failed()
{
    return replyError(503,3003,"施工计划数据读取失败",{});
}

Reply taskArchive(const HttpApiContext &ctx,const QString &id,const QString &closedAt)
{
    QJsonArray counts, alarms, disposals, versions;
    if (!archiveCounts(ctx,id,&counts)) return failed();
    QSqlQuery q(DatabaseManager::instance().database());
    q.prepare("SELECT count(*) FROM alarms WHERE task_id=?");
    q.addBindValue(id);
    if (!q.exec() || !q.next()) return failed();
    const int expected = q.value(0).toInt();
    q.finish();
    AlarmDAO dao;
    const auto records = dao.queryUpdatedSince({},-1,id);
    if (records.size()!=expected) return failed();
    for (const auto &record : records) {
        const auto alarm = alarmJson(record,ctx.mediaBaseUrl,ctx.mediaRootDir);
        alarms.append(alarm);
        auto disposal = alarm.value("dispose").toObject();
        if ((record.status=="disposed" || record.status=="false_alarm")
            && !disposal.value("disposedAt").toString().isEmpty()) {
            disposal["alarmId"] = record.id;
            disposals.append(disposal);
        }
    }
    for (const auto &prefix : {"pad","native"}) {
        q.prepare(QString("SELECT fence_id,version,status,regions_json FROM %1_fences "
                          "JOIN %1_fence_versions USING(fence_id) WHERE task_id=? "
                          "ORDER BY fence_id,version DESC").arg(prefix));
        q.addBindValue(id);
        if (!q.exec()) return failed();
        while (q.next()) {
            auto regions = QJsonDocument::fromJson(q.value(3).toByteArray());
            if (!regions.isArray()) return failed();
            versions.append(QJsonObject{{"fenceId",q.value(0).toString()},{"version",q.value(1).toInt()},
                {"status",q.value(2).toString()},{"regions",regions.array()}});
        }
        if (q.lastError().isValid()) return failed();
    }
    return replyOk(QJsonObject{{"taskId",id},{"alarms",alarms},{"counts",counts},
        {"disposals",disposals},{"fenceVersions",versions},{"archivedAt",closedAt}});
}

QDateTime timestamp(const QString &text)
{
    auto dt = QDateTime::fromString(text,Qt::ISODateWithMs);
    return dt.timeSpec()==Qt::LocalTime ? QDateTime() : dt;
}

// Older installations have no plan catalogue. Retain their IDs without
// inventing dates or station fields when the original QR is unavailable.
Reply tasks(const Request &req, const HttpApiContext &ctx, bool detail, bool archive)
{
    const QString id = detail ? req.pathParam("taskId").trimmed() : QString();
    if (detail && id.isEmpty()) return replyBadRequest("缺少施工计划 ID");
    const QString from = req.queryValue("from"), to = req.queryValue("to");
    const QString station = req.queryValue("stationId").trimmed();
    const auto lo = timestamp(from), hi = timestamp(to);
    if (!detail && ((!from.isEmpty() && !lo.isValid()) || (!to.isEmpty() && !hi.isValid())
        || (lo.isValid() && hi.isValid() && lo>hi)))
        return replyBadRequest("施工时间范围无效，请使用带时区的 ISO 时间");

    auto db = DatabaseManager::instance().database();
    QSqlQuery q(db);
    QStringList sources;
    for (const auto &table : {"pad_plans","pad_checkouts","alarms","pad_fences","native_fences"})
        sources << QString("SELECT DISTINCT task_id FROM %1 WHERE task_id %2")
            .arg(table, detail ? "=:id" : "<>''");
    q.prepare("WITH ids AS (" + sources.join(" UNION ") +
              ") SELECT task_id,plan_json,start_at,end_at,checked_out_at FROM ids "
              "LEFT JOIN pad_plans USING(task_id) LEFT JOIN pad_checkouts USING(task_id)");
    if (detail) q.bindValue(":id",id);
    if (!q.exec()) return failed();
    QMap<QString,QJsonObject> plans;
    QString closedAt = QStringLiteral("");
    while (q.next()) {
        const QString task = q.value(0).toString();
        const auto plan = QJsonDocument::fromJson(q.value(1).toByteArray()).object();
        auto row = QJsonObject{{"taskId",task},{"status",q.value(4).isNull()?"IN_PROGRESS":"CHECKED_OUT"}};
        for (const auto &key : {"stationId","stationName","workType"})
            if (plan.value(key).isString()) row[key] = plan.value(key);
        const int total = plan.value("totalPersonCount").toVariant().toInt();
        if (total>0) row["totalPersonCount"] = total;
        if (!q.value(2).isNull()) row["startAt"] = q.value(2).toString();
        if (!q.value(3).isNull()) row["endAt"] = q.value(3).toString();
        if (detail && !plan.isEmpty()) row["plan"] = plan;
        if (detail && !q.value(4).isNull()) closedAt = q.value(4).toString();
        plans.insert(task,row);
    }
    if (q.lastError().isValid()) return failed();
    if ((!detail || plans.isEmpty()) && !addCountPlans(ctx,id,plans)) return failed();
    if (!detail) {
        auto rows = plans.values();
        std::stable_sort(rows.begin(),rows.end(),[](const QJsonObject &a,const QJsonObject &b){
            return a.value("startAt").toString()>b.value("startAt").toString();
        });
        QJsonArray items;
        for (const auto &row : rows) {
            if (!station.isEmpty() && row.value("stationId").toString()!=station) continue;
            // Include overnight work overlapping either boundary.
            if (lo.isValid() && timestamp(row.value("endAt").toString())<lo) continue;
            const auto start = timestamp(row.value("startAt").toString());
            if (hi.isValid() && (!start.isValid() || start>hi)) continue;
            items.append(row);
        }
        return replyOk(QJsonObject{{"items",items},{"nextCursor",QJsonValue::Null}});
    }
    if (!plans.contains(id)) return replyNotFound("施工计划不存在","taskId");
    if (!archive) return replyOk(plans.value(id));
    return taskArchive(ctx,id,closedAt);
}
} // namespace

void registerTaskRoutes(PadHttpServer *server,const HttpApiContext &ctx)
{
    server->addRoute("GET","/api/tasks",[ctx](const padhttp::Request &req){return tasks(req,ctx,false,false);});
    server->addRoute("GET","/api/tasks/{taskId}",[ctx](const padhttp::Request &req){return tasks(req,ctx,true,false);});
    server->addRoute("GET","/api/tasks/{taskId}/archive",[ctx](const padhttp::Request &req){return tasks(req,ctx,true,true);});
}
} // namespace pad
