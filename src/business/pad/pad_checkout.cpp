// edge-pad-v1 §11.4 / §13.10.3. Both the device and Pad submit the same four IDs.
#include "pad_http_api.h"
#include "pad_request_cache.h"
#include "pad_ws_server.h"
#include "construction_session.h"
#include "database_manager.h"
#include "plan_alarms.h"
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMap>
#include <QSqlQuery>
#include <QVariant>

namespace pad {
namespace {
using padhttp::Reply;

Reply unavailable()
{
    return padhttp::replyError(503,3003,"暂时无法核实销点数据，请检查存储后重试",{});
}

Reply conflict(int code, const QString &message, const QJsonObject &data = {})
{
    Reply r;
    r.status = 409;
    r.body = padhttp::envelopeJson(code,message,{},data);
    return r;
}

struct Snapshot {
    QMap<QString,int> entries[4];
    QJsonArray ids;
    bool matches() const { return entries[0] == entries[1] && entries[2] == entries[3]; }
};

Reply readCounts(const QString &path, const QString &task, const QJsonObject *expected, Snapshot &snapshot)
{
    const QString name = "checkout-counts";
    auto counts = QSqlDatabase::contains(name) ? QSqlDatabase::database(name,false)
                                               : QSqlDatabase::addDatabase("QSQLITE",name);
    if (path.isEmpty()) return unavailable();
    if (counts.databaseName() != path) {
        counts.close();
        counts.setDatabaseName(path);
        counts.setConnectOptions("QSQLITE_OPEN_READONLY");
    }
    if (!counts.isOpen() && !counts.open()) return unavailable();

    // A single SQLite snapshot, latest confirmed record per type/phase, including recounts.
    QSqlQuery q(counts);
    q.prepare("WITH kinds(n,t,p) AS (VALUES (0,'PERSON','BEFORE'),(1,'PERSON','AFTER'),"
              "(2,'TOOL','BEFORE'),(3,'TOOL','AFTER')) "
              "SELECT n,h.id,h.details FROM kinds LEFT JOIN pad_count_history h ON h.id="
              "(SELECT id FROM pad_count_history WHERE plan=? AND type=t AND phase=p "
              "ORDER BY updated_ms DESC,id DESC LIMIT 1) ORDER BY n");
    q.addBindValue(task);
    if (!q.exec()) return unavailable();
    const QStringList fields{"personBeforeCountId","personAfterCountId","toolBeforeCountId","toolAfterCountId"};
    auto &entries = snapshot.entries;
    auto &ids = snapshot.ids;
    while (q.next()) {
        const int i = q.value(0).toInt();
        const auto id = QString("CNT-%1").arg(q.value(1).toLongLong(),16,10,QChar('0'));
        const auto data = QJsonDocument::fromJson(q.value(2).toByteArray());
        if (q.value(1).isNull() || (expected && expected->value(fields.at(i)).toString() != id) || !data.isArray())
            return conflict(4091,"清点记录缺失或已更新，请重新同步",{{"field",fields.at(i)}});
        ids.append(id);
        for (const auto &value : data.array()) {
            const auto obj = value.toObject();
            const auto label = obj.value(i < 2 ? "personId" : "category").toString().trimmed();
            const int n = i < 2 ? 1 : obj.value("count").toInt(-1);
            if (label.isEmpty() || n < 0 || entries[i].contains(label))
                return conflict(4091,"清点明细无效，请重新清点",{{"field",fields.at(i)}});
            if (n) entries[i].insert(label,n);
        }
    }
    if (ids.size() != 4) return unavailable();
    return padhttp::replyOk(QJsonObject{});
}

Reply evaluate(const QString &path, const QString &task, const QJsonObject &body,
               QSqlDatabase db, const QString &key, const QString &at)
{
    const auto operatorId = body.value("operatorId").toString().trimmed();
    if (operatorId.isEmpty() || task.trimmed().isEmpty())
        return padhttp::replyBadRequest("缺少销点人工号或施工计划");
    const int terminal = PadWsServer::checkoutState(task);
    if (terminal < 0) return unavailable();
    if (terminal) return padhttp::replyConflict("施工计划已销点");
    const auto &session = session::ConstructionSession::instance();
    auto &ws = PadWsServer::instance();
    if (!session.isLoggedIn() || session.snapshot().taskId != task)
        return padhttp::replyConflict("施工计划与当前登录会话不符");
    if (ws.countInProgress) return padhttp::replyConflict("清点尚未结束");

    Snapshot snapshot;
    auto result = readCounts(path, task, &body, snapshot);
    if (result.status != 200) return result;
    const auto &ids = snapshot.ids;
    const auto &entries = snapshot.entries;
    if (entries[0] != entries[1]) {
        QJsonArray missing,extra;
        for (const auto &id : entries[0].keys()) if (!entries[1].contains(id)) missing.append(id);
        for (const auto &id : entries[1].keys()) if (!entries[0].contains(id)) extra.append(id);
        return conflict(4092,"工前与工后人员身份不一致",
                        {{"missingPersonIds",missing},{"extraPersonIds",extra}});
    }
    if (entries[2] != entries[3]) {
        QStringList labels = entries[2].keys() + entries[3].keys();
        labels.removeDuplicates();
        QJsonArray diffs;
        for (const auto &label : labels) {
            const int before = entries[2].value(label), after = entries[3].value(label);
            if (before != after) diffs.append(QJsonObject{{"category",label},{"before",before},{"after",after}});
        }
        return conflict(4093,"工前与工后设备类别或数量不一致",{{"diffs",diffs}});
    }
    const int open = unresolvedPlanAlarms(task);
    if (open < 0) return unavailable();
    if (open) {
        QSqlQuery alarms(db);
        alarms.prepare("SELECT id FROM alarms WHERE task_id=? AND "
                       "COALESCE(status,'') NOT IN ('disposed','false_alarm') ORDER BY id");
        alarms.addBindValue(task);
        if (!alarms.exec()) return unavailable();
        QJsonArray pending;
        while (alarms.next()) pending.append(alarms.value(0).toString());
        return conflict(4094,"仍有报警待处置",{{"alarmIds",pending}});
    }
    if (ws.currentStage() != "CHECKOUT")
        return padhttp::replyConflict("请先进入销点核对阶段");
    QSqlQuery save(db);
    save.prepare("INSERT INTO pad_checkouts(task_id,operator_id,request_id,checked_out_at,count_ids)"
                 " VALUES(?,?,?,?,?)");
    save.addBindValue(task);
    save.addBindValue(operatorId);
    save.addBindValue(key);
    save.addBindValue(at);
    save.addBindValue(QString::fromUtf8(QJsonDocument(ids).toJson(QJsonDocument::Compact)));
    if (!save.exec()) return unavailable();
    return padhttp::replyOk(QJsonObject{{"taskId",task},{"status","CHECKED_OUT"},
                                       {"checkedOutAt",at},{"countIds",ids}});
}
} // namespace

bool checkoutCountsMatch(const QString &path, const QString &task)
{
    Snapshot snapshot;
    return readCounts(path,task,nullptr,snapshot).status == 200 && snapshot.matches();
}

padhttp::Reply checkoutTask(const QString &path, const QString &task, const QJsonObject &body)
{
    QString error;
    const auto key = RequestIdCache::requireRequestId(body,&error);
    if (key.isEmpty()) return padhttp::replyBadRequest(error);
    auto db = DatabaseManager::instance().database();
    if (!db.isOpen()) return unavailable();
    // The receipt and irreversible transition must commit together. Replay before checking login.
    QSqlQuery begin(db);
    if (!begin.exec("BEGIN IMMEDIATE")) return unavailable();
    begin.finish();
    RequestIdCache cache;
    CachedReply previous;
    if (cache.lookup(key,&previous)) {
        db.rollback();
        padhttp::Reply r;
        r.status = previous.status;
        r.body = previous.body;
        if (!previous.contentType.isEmpty()) r.contentType = previous.contentType;
        return r;
    }
    const auto at = QDateTime::currentDateTimeUtc().toOffsetFromUtc(8*3600).toString(Qt::ISODate);
    const auto reply = evaluate(path,task,body,db,key,at);
    QSqlQuery receipt(db);
    receipt.prepare("INSERT INTO pad_request_cache(request_id,route,http_status,content_type,body,created_at)"
                    " VALUES(?,?,?,?,?,?)");
    receipt.addBindValue(key);
    receipt.addBindValue("POST /api/tasks/"+task+"/checkout");
    receipt.addBindValue(reply.status);
    receipt.addBindValue(reply.contentType);
    receipt.addBindValue(QString::fromUtf8(reply.body));
    receipt.addBindValue(QDateTime::currentDateTime().toString(Qt::ISODate));
    if (!receipt.exec() || !db.commit()) {
        db.rollback();
        return unavailable();
    }
    if (reply.status == 200) PadWsServer::instance().finishCheckout(task,at);
    return reply;
}
} // namespace pad
