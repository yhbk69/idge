/* 蔡超添加
数据库相关管理。 
*/
// ============================================================================
// business_db_manager.cpp - 人员点名 / 设备盘点业务库实现
// ============================================================================
//
// 全部使用原生 sqlite3 预编译语句（prepare_v2/bind/step/finalize），不使用 Qt SQL。
// 生命周期约定：
//   - 每个函数各自 sqlite3_prepare_v2 出局部 stmt，成功/失败路径都必须 sqlite3_finalize，
//     避免语句泄漏（下面各查询严格成对 finalize）。
//   - bind 文本一律用 SQLITE_TRANSIENT，让 sqlite 立即拷贝，避免临时 c_str() 悬垂。
//   - SELECT 用列序号硬编码，依赖建表列顺序，改表结构需同步改这里。
//
// 事务：仅两个 replace* 方法显式开事务（BEGIN IMMEDIATE ... COMMIT），
//       其余单语句操作依赖 sqlite 自动提交。未开启 WAL（journal 默认模式）。
//
// ============================================================================
#include "business_db_manager.h"
#include <iostream>
#include <cstring>
#include <ctime>
#include <sstream>
#include <iomanip>
#include <map>
#include <utility>

BusinessDBManager::BusinessDBManager() : db_(nullptr), initialized_(false) {}

BusinessDBManager::~BusinessDBManager() {
    close();
}

// 打开库文件：sqlite3_open 成功(含首次创建空文件)后立即建表；建表失败则回滚关闭句柄，
// 保证 initialized_ 不会在库不完整时被置真。IF NOT EXISTS 使重复 open 幂等。
bool BusinessDBManager::open(const std::string& db_path) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    int ret = sqlite3_open(db_path.c_str(), &db_);
    if (ret != SQLITE_OK) {
        std::cerr << "Failed to open database: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    
    if (sqlite3_create_function_v2(db_, "pad_upload_metadata", 0, SQLITE_UTF8, this,
            [](sqlite3_context *ctx, int, sqlite3_value **) {
                auto *self = static_cast<BusinessDBManager *>(sqlite3_user_data(ctx));
                if (self->uploadMetadata_.empty()) sqlite3_result_null(ctx);
                else sqlite3_result_text(ctx,self->uploadMetadata_.c_str(),-1,SQLITE_TRANSIENT);
            }, nullptr,nullptr,nullptr) != SQLITE_OK || !createTables()) {
        close();
        return false;
    }
    
    initialized_ = true;
    return true;
}

// 释放连接句柄并把指针置空，避免析构 + 手动 close 造成 double-close。
void BusinessDBManager::close() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
    initialized_ = false;
}

// ============================================================================
// createTables - 幂等建立 6 张表（父表 tasks 在前，子表随后）
// ============================================================================
// tasks(1) ─┬─ face_records(N)
//           ├─ cancellation_photos(N)
//           ├─ cancellation_matches(N)
//           └─ equipment_photos(N) ── equipment_detections(N)
// 各外键写了 ON DELETE CASCADE，但本文件从未 PRAGMA foreign_keys=ON，
// sqlite 默认关闭外键强制，因此这些 CASCADE 实际不生效——级联删除完全依赖
// deleteTask()/deleteXxxByTask() 的手工 DELETE。切勿删掉那些手工删除语句。
// ============================================================================
bool BusinessDBManager::createTables() {
    const char* create_tasks_table = R"(
        CREATE TABLE IF NOT EXISTS tasks (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            name TEXT NOT NULL,
            type TEXT NOT NULL,
            create_time TEXT NOT NULL,
            folder_path TEXT,
            registered_count INTEGER DEFAULT 0,
            cancelled_count INTEGER DEFAULT 0,
            is_cancelled INTEGER DEFAULT 0,
            parent_task_id INTEGER DEFAULT 0
        );
    )";
    
    const char* create_face_records_table = R"(
        CREATE TABLE IF NOT EXISTS face_records (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            task_id INTEGER NOT NULL,
            feature_blob BLOB,
            original_photo_path TEXT,
            processed_photo_path TEXT,
            face_photo_path TEXT,
            face_index INTEGER DEFAULT 0,
            is_duplicate INTEGER DEFAULT 0,
            similar_to_id INTEGER DEFAULT 0,
            FOREIGN KEY (task_id) REFERENCES tasks(id) ON DELETE CASCADE
        );
    )";

    const char* create_cancellation_photos_table = R"(
        CREATE TABLE IF NOT EXISTS cancellation_photos (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            task_id INTEGER NOT NULL,
            original_photo_path TEXT NOT NULL DEFAULT '',
            processed_photo_path TEXT NOT NULL DEFAULT '',
            FOREIGN KEY (task_id) REFERENCES tasks(id) ON DELETE CASCADE
        );
    )";

    const char* create_cancellation_matches_table = R"(
        CREATE TABLE IF NOT EXISTS cancellation_matches (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            task_id INTEGER NOT NULL,
            registration_record_id INTEGER DEFAULT 0,
            registration_image TEXT NOT NULL DEFAULT '',
            cancellation_image TEXT NOT NULL DEFAULT '',
            similarity REAL DEFAULT 0,
            status INTEGER DEFAULT 0,
            FOREIGN KEY (task_id) REFERENCES tasks(id) ON DELETE CASCADE
        );
    )";

    const char* create_equipment_photos_table = R"(
        CREATE TABLE IF NOT EXISTS equipment_photos (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            task_id INTEGER NOT NULL,
            phase INTEGER NOT NULL DEFAULT 0,
            original_photo_path TEXT NOT NULL DEFAULT '',
            processed_photo_path TEXT NOT NULL DEFAULT '',
            FOREIGN KEY (task_id) REFERENCES tasks(id) ON DELETE CASCADE
        );
    )";

    const char* create_equipment_detections_table = R"(
        CREATE TABLE IF NOT EXISTS equipment_detections (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            photo_id INTEGER NOT NULL,
            class_index INTEGER NOT NULL DEFAULT 0,
            label TEXT NOT NULL DEFAULT '',
            confidence REAL NOT NULL DEFAULT 0,
            x1 INTEGER NOT NULL DEFAULT 0,
            y1 INTEGER NOT NULL DEFAULT 0,
            x2 INTEGER NOT NULL DEFAULT 0,
            y2 INTEGER NOT NULL DEFAULT 0,
            FOREIGN KEY (photo_id) REFERENCES equipment_photos(id) ON DELETE CASCADE
        );
    )";
    
    char* err_msg = nullptr;
    
    if (sqlite3_exec(db_, create_tasks_table, nullptr, nullptr, &err_msg) != SQLITE_OK) {
        std::cerr << "Failed to create tasks table: " << err_msg << std::endl;
        sqlite3_free(err_msg);
        return false;
    }
    
    if (sqlite3_table_column_metadata(db_, nullptr, "tasks", "plan_id", nullptr, nullptr,
                                      nullptr, nullptr, nullptr) != SQLITE_OK &&
        sqlite3_exec(db_, "ALTER TABLE tasks ADD COLUMN plan_id TEXT", nullptr, nullptr,
                     &err_msg) != SQLITE_OK) {
        std::cerr << "Failed to add plan association: " << err_msg << std::endl;
        sqlite3_free(err_msg);
        return false;
    }

    if (sqlite3_exec(db_, create_face_records_table, nullptr, nullptr, &err_msg) != SQLITE_OK) {
        std::cerr << "Failed to create face_records table: " << err_msg << std::endl;
        sqlite3_free(err_msg);
        return false;
    }

    if (sqlite3_exec(db_, create_cancellation_photos_table, nullptr, nullptr, &err_msg) != SQLITE_OK) {
        std::cerr << "Failed to create cancellation_photos table: " << err_msg << std::endl;
        sqlite3_free(err_msg);
        return false;
    }

    if (sqlite3_exec(db_, create_cancellation_matches_table, nullptr, nullptr, &err_msg) != SQLITE_OK) {
        std::cerr << "Failed to create cancellation_matches table: " << err_msg << std::endl;
        sqlite3_free(err_msg);
        return false;
    }

    if (sqlite3_exec(db_, create_equipment_photos_table, nullptr, nullptr, &err_msg) != SQLITE_OK) {
        std::cerr << "Failed to create equipment_photos table: " << err_msg << std::endl;
        sqlite3_free(err_msg);
        return false;
    }

    if (sqlite3_exec(db_, create_equipment_detections_table, nullptr, nullptr, &err_msg) != SQLITE_OK) {
        std::cerr << "Failed to create equipment_detections table: " << err_msg << std::endl;
        sqlite3_free(err_msg);
        return false;
    }

    // ── 人工修正列（2026-12-22）：三张明细表加"来源/排除"，face_records 再加姓名工号。
    // 只走 ALTER 追加、不动 CREATE：老库新库列都固定排在既有列之后，SELECT * 的下标读法才不乱。
    auto ensureColumn = [this](const char* table, const char* column, const char* decl) -> bool {
        if (sqlite3_table_column_metadata(db_, nullptr, table, column, nullptr, nullptr,
                                          nullptr, nullptr, nullptr) == SQLITE_OK)
            return true;
        std::string sql = std::string("ALTER TABLE ") + table + " ADD COLUMN " + column + " " + decl;
        char* err = nullptr;
        if (sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
            std::cerr << "Failed to add column " << table << "." << column << ": " << err << std::endl;
            sqlite3_free(err);
            return false;
        }
        return true;
    };
    if (!ensureColumn("face_records", "source", "TEXT NOT NULL DEFAULT 'AI'") ||
        !ensureColumn("face_records", "excluded", "INTEGER NOT NULL DEFAULT 0") ||
        !ensureColumn("face_records", "person_name", "TEXT NOT NULL DEFAULT ''") ||
        !ensureColumn("face_records", "person_no", "TEXT NOT NULL DEFAULT ''") ||
        !ensureColumn("cancellation_matches", "source", "TEXT NOT NULL DEFAULT 'AI'") ||
        !ensureColumn("cancellation_matches", "person_name", "TEXT NOT NULL DEFAULT ''") ||
        !ensureColumn("equipment_detections", "source", "TEXT NOT NULL DEFAULT 'AI'") ||
        !ensureColumn("equipment_detections", "excluded", "INTEGER NOT NULL DEFAULT 0"))
        return false;

    // ── 工器具目录（100 槽位）：24 类 AI 标签有名有姓，其余留空名占位（界面显示代号）。
    // 名单本身是"示例占位"，后期现场改表即可；ai_label 是 AI/人工行在明细里的合并键。
    const char* create_tool_catalog = R"(
        CREATE TABLE IF NOT EXISTS tool_catalog(
            code TEXT PRIMARY KEY, name TEXT NOT NULL DEFAULT '',
            ai_label TEXT NOT NULL DEFAULT '', group_code TEXT NOT NULL,
            group_name TEXT NOT NULL, pinyin TEXT NOT NULL DEFAULT '');
    )";
    if (sqlite3_exec(db_, create_tool_catalog, nullptr, nullptr, &err_msg) != SQLITE_OK) {
        std::cerr << "Failed to create tool_catalog: " << err_msg << std::endl;
        sqlite3_free(err_msg);
        return false;
    }
    seedToolCatalog();
    
    // Snapshot each confirmed count. Later recounts replace detail rows in the local
    // application, so joining live detail rows during Pad synchronization loses history.
    const char *historySchema = R"SQL(
        SAVEPOINT count_schema;
        CREATE TABLE IF NOT EXISTS plan_workflow(plan TEXT PRIMARY KEY, stage TEXT NOT NULL);
        CREATE TABLE IF NOT EXISTS pad_count_history(
            id INTEGER PRIMARY KEY, plan TEXT NOT NULL, type TEXT NOT NULL,
            phase TEXT NOT NULL, updated_ms INTEGER NOT NULL, photos TEXT NOT NULL,
            details TEXT NOT NULL);
        CREATE INDEX IF NOT EXISTS pad_counts_plan_time ON pad_count_history(plan,updated_ms,id);
        CREATE TABLE IF NOT EXISTS pad_count_origin(
            history_id INTEGER PRIMARY KEY, local_task INTEGER NOT NULL, metadata TEXT,
            request_id TEXT UNIQUE);
        DROP TRIGGER IF EXISTS record_edge_count;
        CREATE TRIGGER record_edge_count AFTER UPDATE OF registered_count,cancelled_count ON tasks
        WHEN NEW.plan_id IS NOT NULL AND NEW.plan_id <> '' AND NEW.type IN ('registration','equipment_registration')
        BEGIN
          INSERT INTO pad_count_history(plan,type,phase,updated_ms,photos,details)
          SELECT NEW.plan_id, CASE NEW.type WHEN 'registration' THEN 'PERSON' ELSE 'TOOL' END,
            CASE NEW.is_cancelled WHEN 1 THEN 'AFTER' ELSE 'BEFORE' END,
            max(CAST((julianday('now')-2440587.5)*86400000 AS INTEGER),
                COALESCE((SELECT MAX(updated_ms)+1 FROM pad_count_history),0)),
            CASE WHEN NEW.type='equipment_registration' THEN
                (SELECT json_group_array(original_photo_path) FROM equipment_photos WHERE task_id=NEW.id AND phase=NEW.is_cancelled AND original_photo_path<>'')
              WHEN NEW.is_cancelled=1 THEN
                (SELECT json_group_array(original_photo_path) FROM cancellation_photos WHERE task_id=NEW.id)
              ELSE (SELECT json_group_array(DISTINCT original_photo_path) FROM face_records WHERE task_id=NEW.id AND excluded=0) END,
            CASE WHEN NEW.type='equipment_registration' THEN
                (SELECT json_group_array(json_object('category',label,'count',n,'source',src)) FROM
                   (SELECT d.label AS label, count(*) AS n,
                     CASE WHEN SUM(d.source='MANUAL')=count(*) THEN 'MANUAL'
                          WHEN SUM(d.source='MANUAL')=0 THEN 'AI' ELSE 'MIXED' END AS src
                    FROM equipment_detections d JOIN equipment_photos p ON p.id=d.photo_id
                    WHERE p.task_id=NEW.id AND p.phase=NEW.is_cancelled AND d.excluded=0 GROUP BY d.label))
              WHEN NEW.is_cancelled=1 THEN
                (SELECT json_group_array(json_object('personId',CASE WHEN status=1 THEN 'P-'||registration_record_id
                   ELSE 'U-'||id END,'path',cancellation_image,'source',source,'name',person_name))
                   FROM cancellation_matches WHERE task_id=NEW.id AND status IN (1,2))
              ELSE (SELECT json_group_array(json_object('personId','P-'||id,'path',face_photo_path,'source',source,'name',person_name,'no',person_no))
                    FROM face_records WHERE task_id=NEW.id AND is_duplicate=0 AND excluded=0) END;
          INSERT INTO pad_count_origin(history_id,local_task,metadata,request_id)
          VALUES(last_insert_rowid(), NEW.id, pad_upload_metadata(), json_extract(pad_upload_metadata(),'$.requestId'));
        END;
        RELEASE count_schema;
    )SQL";
    if (sqlite3_exec(db_, historySchema, nullptr, nullptr, &err_msg) != SQLITE_OK) {
        std::cerr << "Failed to initialize count history: " << err_msg << std::endl;
        sqlite3_free(err_msg);
        return false;
    }
    return true;
}

// ============================================================================
// 工器具目录：100 个槽位一次灌满。24 个 AI 类有名有姓（中文名对齐 model 库
// label_zh.txt，ai_label 是明细合并键）；其余是空名占位（界面显代号、不可选），
// 后期换真实名单 = UPDATE tool_catalog.name/group_name，不动代码。
// ============================================================================
void BusinessDBManager::seedToolCatalog() {
    int rows = 0;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT count(*) FROM tool_catalog;", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) rows = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }
    if (rows > 0) return;   // 已有数据（含运维改过名）不重灌，幂等

    struct Item { const char* code; const char* name; const char* aiLabel; const char* pinyin; };
    struct Group { const char* code; const char* name; int slots; std::vector<Item> items; };
    const std::vector<Group> groups = {
        {"A", "扳手类", 7, {
            {"A1", "活动扳手", "Adjustable Wrench", "hkbs"},
            {"A2", "呆扳手", "Non Adjustable Wrench", "db"},
            {"A3", "内六角扳手", "Allen Key", "nljhbs"},
            {"A4", "内六角扳手套装", "Allen Key Set", "nljhbstz"}}},
        {"B", "螺丝刀类", 4, {
            {"B1", "一字螺丝刀", "Flathead Screwdriver", "yzlst"},
            {"B2", "十字螺丝刀", "Phillips Screwdriver", "szlst"}}},
        {"C", "钳子类", 5, {
            {"C1", "钢丝钳", "Regular Pliers", "gsq"},
            {"C2", "尖嘴钳", "Needle-Nose Pliers", "jzq"},
            {"C3", "剪线钳", "Cutting Pliers", "jxq"}}},
        {"D", "切削刀具", 5, {
            {"D1", "手锯", "Hand Saw", "sj"},
            {"D2", "美工刀", "Utility Cutter", "mgd"},
            {"D3", "刀具", "Knife", "dj"},
            {"D4", "剪刀", "Scissors", "jd"}}},
        {"E", "测量工具", 5, {
            {"E1", "钢直尺", "Steel Ruler", "gzc"},
            {"E2", "卷尺", "Tape Measure", "jc"},
            {"E3", "游标卡尺", "Vernier Calipers", "ybkc"}}},
        {"F", "敲击/电工", 4, {
            {"F1", "羊角锤", "Claw Hammer", "yjc"},
            {"F2", "电压测试仪", "Voltage Tester", "dytsy"}}},
        {"G", "紧固耗材", 7, {
            {"G1", "螺栓", "Bolt", "ll"},
            {"G2", "螺母", "Nut", "lm"},
            {"G3", "螺丝", "Screw", "ls"},
            {"G4", "钉子", "Nail", "dz"}}},
        {"H", "辅助用品", 4, {
            {"H1", "刷子", "Brush", "sz"},
            {"H2", "生料带", "PTFE Thread Seal Tape", "sld"}}},
        {"I", "电动工具", 12, {}},
        {"J", "登高工具", 8, {}},
        {"K", "防护用具", 10, {}},
        {"L", "照明/警示", 8, {}},
        {"M", "焊接/切割", 7, {}},
        {"N", "仪器仪表", 6, {}},
        {"O", "杂项", 8, {}},
    };

    const char* sql = "INSERT OR IGNORE INTO tool_catalog"
                      "(code,name,ai_label,group_code,group_name,pinyin) VALUES (?,?,?,?,?,?);";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return;
    sqlite3_exec(db_, "BEGIN;", nullptr, nullptr, nullptr);
    for (const auto& group : groups) {
        for (int i = 1; i <= group.slots; ++i) {
            Item item{"", "", "", ""};
            std::string code = std::string(group.code) + std::to_string(i);
            for (const auto& it : group.items)
                if (code == it.code) item = it;
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            sqlite3_bind_text(stmt, 1, code.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, item.name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 3, item.aiLabel, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 4, group.code, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 5, group.name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 6, item.pinyin, -1, SQLITE_TRANSIENT);
            sqlite3_step(stmt);
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr);
}

std::vector<ToolCatalogEntry> BusinessDBManager::getToolCatalog() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<ToolCatalogEntry> entries;
    if (!initialized_) return entries;
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "SELECT code,name,ai_label,group_code,group_name,pinyin FROM tool_catalog ORDER BY code;";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return entries;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        auto text = [stmt](int col) -> std::string {
            const unsigned char* v = sqlite3_column_text(stmt, col);
            return v ? reinterpret_cast<const char*>(v) : std::string();
        };
        ToolCatalogEntry e;
        e.code = text(0); e.name = text(1); e.aiLabel = text(2);
        e.groupCode = text(3); e.groupName = text(4); e.pinyin = text(5);
        entries.push_back(std::move(e));
    }
    sqlite3_finalize(stmt);
    return entries;
}

std::pair<std::string, std::string>
BusinessDBManager::lastCountHistorySnapshot(const std::string& plan,
                                            const std::string& type,
                                            const std::string& phase) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!initialized_) return {};
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "SELECT photos, details FROM pad_count_history "
                      "WHERE plan=? AND type=? AND phase=? ORDER BY updated_ms DESC LIMIT 1;";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return {};
    sqlite3_bind_text(stmt, 1, plan.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, type.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, phase.c_str(), -1, SQLITE_TRANSIENT);
    std::pair<std::string, std::string> out;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        auto text = [stmt](int col) -> std::string {
            const unsigned char* v = sqlite3_column_text(stmt, col);
            return v ? reinterpret_cast<const char*>(v) : std::string();
        };
        out.first = text(0);
        out.second = text(1);
    }
    sqlite3_finalize(stmt);
    return out;
}

// 新建任务：返回自增 rowid（last_insert_rowid），失败返回 -1。
// create_time 用本地时间格式化成 "%Y-%m-%d %H:%M:%S" 文本存列；
// 注意 localtime() 返回静态缓冲、非线程安全，本类约定单线程使用故可接受。
// type 由调用方决定，决定后续 getRegistrationTasks/getTasksByType 的归类。
int BusinessDBManager::createTask(const std::string& name, const std::string& type, const std::string& folder_path) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!initialized_) return -1;
    
    // 获取当前时间
    auto now = std::time(nullptr);
    auto tm = *std::localtime(&now);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    std::string create_time = oss.str();
    
    const char* sql = "INSERT INTO tasks (name, type, create_time, folder_path, plan_id) VALUES (?, ?, ?, ?, ?);";
    sqlite3_stmt* stmt;
    
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "Failed to prepare statement: " << sqlite3_errmsg(db_) << std::endl;
        return -1;
    }
    
    sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, type.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, create_time.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, folder_path.c_str(), -1, SQLITE_TRANSIENT);
    const std::string plan = planProvider_ ? planProvider_() : std::string();
    if (!plan.empty()) sqlite3_bind_text(stmt, 5, plan.c_str(), -1, SQLITE_TRANSIENT);
    
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        std::cerr << "Failed to insert task: " << sqlite3_errmsg(db_) << std::endl;
        sqlite3_finalize(stmt);
        return -1;
    }
    
    int task_id = sqlite3_last_insert_rowid(db_);
    sqlite3_finalize(stmt);
    
    return task_id;
}

/**
 * @brief 覆盖写三个计数/标记
 * @return true 只表示"SQL 跑通了"，**不代表有行被改**：task_id 不存在时 sqlite3_step 同样
 *         返回 SQLITE_DONE。要确认真的改到了得先 getTask 校验存在性
 * @note 不是 patch：三列每次都被整体覆盖，传 0 就是清零（头文件已注明，别在这里加"传 -1 跳过"
 *       这种半吊子语义，调用方（roll_call/equipment 服务）现在都是先读全量再写回）
 */
bool BusinessDBManager::updateTask(int task_id, int registered_count, int cancelled_count, int is_cancelled) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!initialized_) return false;
    
    const char* sql = "UPDATE tasks SET registered_count = ?, cancelled_count = ?, is_cancelled = ? WHERE id = ?;";
    sqlite3_stmt* stmt;
    
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    
    sqlite3_bind_int(stmt, 1, registered_count);
    sqlite3_bind_int(stmt, 2, cancelled_count);
    sqlite3_bind_int(stmt, 3, is_cancelled);
    sqlite3_bind_int(stmt, 4, task_id);
    
    bool success = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    
    return success;
}

// 删除任务：因外键/CASCADE 未生效（未 PRAGMA foreign_keys=ON），必须在此手工按序级联，
// 先删各子表数据（cancellation/equipment/face），再删父表 tasks 行。
// 这里各步是独立的自动提交语句、非单事务，中途失败可能残留部分删除（可接受，重删幂等）。
// deleteEquipmentDataByTask 内部又按"先 detection 后 photo"两级删除，勿调换顺序。
bool BusinessDBManager::deleteTask(int task_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!initialized_) return false;

    deleteCancellationDataByTask(task_id);
    deleteEquipmentDataByTask(task_id);
    
    // 先删除关联的人脸记录
    deleteFaceRecordsByTask(task_id);
    
    const char* sql = "DELETE FROM tasks WHERE id = ?;";
    sqlite3_stmt* stmt;
    
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    
    sqlite3_bind_int(stmt, 1, task_id);
    
    bool success = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    
    return success;
}

// 单行查 tasks。列序号硬编码（0..8）依赖 createTables 里的列顺序，加列/换序要同步这里。
// 判"没有这一行"的方式是返回的 task.id == 0（Task task = {0} 把整个结构体清零），
// 调用方不能拿 name 空不空当判据——folder_path 是可空列，name 理论上也可能被业务写成空。
// ⚠ 各列直接 reinterpret_cast 成 const char* 交给 std::string：SQLite 对 SQL NULL 的文本
// 取法给的是 0 长度空串，所以 folder_path 为 NULL 时拿到空串是安全的；但内存不足或
// UTF-8 转换失败时 column_text 会返回真 NULL，那时 std::string(nullptr) 是未定义行为。
// NOTE: 全仓没有做这层防护（各 getter 同此写法），要加就一起加，别只补一个函数。
Task BusinessDBManager::getTask(int task_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    Task task = {0};
    if (!initialized_) return task;
    
    const char* sql = "SELECT * FROM tasks WHERE id = ?;";
    sqlite3_stmt* stmt;
    
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return task;
    }
    
    sqlite3_bind_int(stmt, 1, task_id);
    
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        task.id = sqlite3_column_int(stmt, 0);
        task.name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        task.type = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        task.create_time = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        task.folder_path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        task.registered_count = sqlite3_column_int(stmt, 5);
        task.cancelled_count = sqlite3_column_int(stmt, 6);
        task.is_cancelled = sqlite3_column_int(stmt, 7);
        task.parent_task_id = sqlite3_column_int(stmt, 8);
    }
    
    sqlite3_finalize(stmt);
    return task;
}

// 全部任务，按 create_time 文本倒序。
// NOTE(取舍): create_time 是 "%Y-%m-%d %H:%M:%S" 定宽文本，字典序==时间序，所以直接
// ORDER BY 文本就行；但它**不含时区且来自 localtime()**，墙钟被改过（NTP 回拨）之后
// 建的任务会排在更早的位置。同一秒内创建的两个任务顺序不定，界面别把它当稳定 id 序列用。
// 行解析与 getTask/getRegistrationTasks/getTasksByType 是四份重复代码，
// 改 tasks 表结构时四处都要动（漏一处的现象是列错位而不是报错）。
std::vector<Task> BusinessDBManager::getAllTasks() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<Task> tasks;
    if (!initialized_) return tasks;
    
    const char* sql = "SELECT * FROM tasks ORDER BY create_time DESC;";
    sqlite3_stmt* stmt;
    
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return tasks;
    }
    
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        Task task;
        task.id = sqlite3_column_int(stmt, 0);
        task.name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        task.type = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        task.create_time = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        task.folder_path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        task.registered_count = sqlite3_column_int(stmt, 5);
        task.cancelled_count = sqlite3_column_int(stmt, 6);
        task.is_cancelled = sqlite3_column_int(stmt, 7);
        task.parent_task_id = sqlite3_column_int(stmt, 8);
        tasks.push_back(task);
    }
    
    sqlite3_finalize(stmt);
    return tasks;
}

// 只回 type 恰为 'registration' 的任务：盘点任务（equipment_registration）用 LIKE 会误纳，
// 这里等值比较所以它不会混进来；注销任务也不是"新任务"，不在这张结果集里（见 service README）
std::vector<Task> BusinessDBManager::getRegistrationTasks() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<Task> tasks;
    if (!initialized_) return tasks;
    
    const char* sql = "SELECT * FROM tasks WHERE type = 'registration' ORDER BY create_time DESC;";
    sqlite3_stmt* stmt;
    
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return tasks;
    }
    
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        Task task;
        task.id = sqlite3_column_int(stmt, 0);
        task.name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        task.type = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        task.create_time = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        task.folder_path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        task.registered_count = sqlite3_column_int(stmt, 5);
        task.cancelled_count = sqlite3_column_int(stmt, 6);
        task.is_cancelled = sqlite3_column_int(stmt, 7);
        task.parent_task_id = sqlite3_column_int(stmt, 8);
        tasks.push_back(task);
    }
    
    sqlite3_finalize(stmt);
    return tasks;
}

// 插入人脸记录：feature 先经 featureToBlob 转裸字节 BLOB 再 bind。
// is_duplicate/similar_to_id 由上层比对逻辑决定：重复项仍入库，只是置 is_duplicate=1
// 并用 similar_to_id 指向首个唯一记录，从而保留"谁和谁撞脸"的可追溯链。
int BusinessDBManager::insertFaceRecord(const FaceRecord& record) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!initialized_) return -1;
    
    const char* sql = R"(
        INSERT INTO face_records 
        (task_id, feature_blob, original_photo_path, processed_photo_path, 
         face_photo_path, face_index, is_duplicate, similar_to_id) 
        VALUES (?, ?, ?, ?, ?, ?, ?, ?);
    )";
    
    sqlite3_stmt* stmt;
    
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return -1;
    }
    
    std::vector<uint8_t> blob = featureToBlob(record.feature);
    
    sqlite3_bind_int(stmt, 1, record.task_id);
    sqlite3_bind_blob(stmt, 2, blob.data(), blob.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, record.original_photo_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, record.processed_photo_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, record.face_photo_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 6, record.face_index);
    sqlite3_bind_int(stmt, 7, record.is_duplicate);
    sqlite3_bind_int(stmt, 8, record.similar_to_id);
    
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return -1;
    }
    
    int record_id = sqlite3_last_insert_rowid(db_);
    sqlite3_finalize(stmt);
    
    return record_id;
}

// 只删 face_records 表的行，**不删磁盘上的人脸裁剪图**，也不碰 tasks 行。
// 与 updateTask 同样的返回语义：true 只代表 SQL 成功，删了 0 行也是 true。
bool BusinessDBManager::deleteFaceRecordsByTask(int task_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!initialized_) return false;
    
    const char* sql = "DELETE FROM face_records WHERE task_id = ?;";
    sqlite3_stmt* stmt;
    
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    
    sqlite3_bind_int(stmt, 1, task_id);
    
    bool success = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    
    return success;
}

// 点名注册落库原子化（审计 P2-27）：删旧 + 批量插新 + 任务统计在同一个
// BEGIN IMMEDIATE 事务里完成，任一步失败整体 ROLLBACK——掉电不再出现
// "旧记录已删、新记录只插了一半"的半更新态（与 replaceCancellationData 同一口径）。
// unique_index 是每条记录对应的"去重序号"原值（face.similar_to_index）：
// is_duplicate=0 时以落库 rowid 登记进映射；is_duplicate=1 时按映射改写 similar_to_id。
// 顺序敏感：唯一脸必须先于指向它的重复脸入库（服务层按照片序构造，天然满足）。
bool BusinessDBManager::replaceFaceRecordsForTask(
    int task_id,
    const std::vector<FaceRecord>& records,
    const std::vector<int>& unique_index,
    int registered_count) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!initialized_) return false;
    if (unique_index.size() != records.size()) return false;

    if (sqlite3_exec(db_, "BEGIN IMMEDIATE TRANSACTION;", nullptr, nullptr, nullptr) != SQLITE_OK)
        return false;
    auto rollback = [this]() { sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr); };

    std::map<int, int> index_to_record_id;
    const char* delSql = "DELETE FROM face_records WHERE task_id = ?;";
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, delSql, -1, &stmt, nullptr) != SQLITE_OK) { rollback(); return false; }
        sqlite3_bind_int(stmt, 1, task_id);
        bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
        sqlite3_finalize(stmt);
        if (!ok) { rollback(); return false; }
    }

    const char* insSql = R"(
        INSERT INTO face_records
        (task_id, feature_blob, original_photo_path, processed_photo_path,
         face_photo_path, face_index, is_duplicate, similar_to_id,
         source, excluded, person_name, person_no)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);
    )";
    for (size_t i = 0; i < records.size(); ++i) {
        FaceRecord rec = records[i];
        if (rec.is_duplicate) {
            auto it = index_to_record_id.find(unique_index[i]);
            // 映射缺失 = 重复脸先于唯一脸入库或序号越界，属脏数据 → 整批回滚，
            // 而不是静默写 similar_to_id=0 把溯源关系弄丢。
            if (it == index_to_record_id.end()) { rollback(); return false; }
            rec.similar_to_id = it->second;
        }
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, insSql, -1, &stmt, nullptr) != SQLITE_OK) { rollback(); return false; }
        std::vector<uint8_t> blob = featureToBlob(rec.feature);
        sqlite3_bind_int(stmt, 1, rec.task_id);
        sqlite3_bind_blob(stmt, 2, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, rec.original_photo_path.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, rec.processed_photo_path.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, rec.face_photo_path.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 6, rec.face_index);
        sqlite3_bind_int(stmt, 7, rec.is_duplicate);
        sqlite3_bind_int(stmt, 8, rec.similar_to_id);
        sqlite3_bind_text(stmt, 9, rec.source.empty() ? "AI" : rec.source.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 10, rec.excluded);
        sqlite3_bind_text(stmt, 11, rec.person_name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 12, rec.person_no.c_str(), -1, SQLITE_TRANSIENT);
        bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
        int record_id = ok ? sqlite3_last_insert_rowid(db_) : -1;
        sqlite3_finalize(stmt);
        if (!ok) { rollback(); return false; }
        if (!rec.is_duplicate) index_to_record_id[unique_index[i]] = record_id;
    }

    const char* updSql = "UPDATE tasks SET registered_count = ?, cancelled_count = ?, is_cancelled = ? WHERE id = ?;";
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, updSql, -1, &stmt, nullptr) != SQLITE_OK) { rollback(); return false; }
        sqlite3_bind_int(stmt, 1, registered_count);
        sqlite3_bind_int(stmt, 2, 0);
        sqlite3_bind_int(stmt, 3, 0);
        sqlite3_bind_int(stmt, 4, task_id);
        bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
        sqlite3_finalize(stmt);
        if (!ok) { rollback(); return false; }
    }

    if (sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        rollback();
        return false;
    }
    return true;
}

// 按 task 取全部人脸（含 is_duplicate=1 的那些，比对页要显示"谁和谁撞脸"就得拿全集）。
// 每条都会把 feature_blob 还原成 512 个 float（2KB），百人级任务一次几 MB 内存，
// 这是刻意的"整批取回内存再算"：匹配阶段本来就一轮要扫全集，逐条查会退化成 N 次 SQL。
// 换识别模型后维度变了也不报错——blobToFeature 按字节数除 4 决定长度，
// 旧库里的 512 维会和新的向量混着参与点积（结果不可信），所以换模型必须清库重录。
std::vector<FaceRecord> BusinessDBManager::getFaceRecordsByTask(int task_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<FaceRecord> records;
    if (!initialized_) return records;
    
    const char* sql = "SELECT * FROM face_records WHERE task_id = ?;";
    sqlite3_stmt* stmt;
    
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return records;
    }
    
    sqlite3_bind_int(stmt, 1, task_id);
    
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        FaceRecord record;
        record.id = sqlite3_column_int(stmt, 0);
        record.task_id = sqlite3_column_int(stmt, 1);
        
        const void* blob = sqlite3_column_blob(stmt, 2);
        int blob_size = sqlite3_column_bytes(stmt, 2);
        record.feature = blobToFeature(blob, blob_size);
        
        record.original_photo_path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        record.processed_photo_path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        record.face_photo_path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5));
        record.face_index = sqlite3_column_int(stmt, 6);
        record.is_duplicate = sqlite3_column_int(stmt, 7);
        record.similar_to_id = sqlite3_column_int(stmt, 8);
        if (sqlite3_column_count(stmt) > 12) {
            auto text = [stmt](int col) -> std::string {
                const unsigned char* v = sqlite3_column_text(stmt, col);
                return v ? reinterpret_cast<const char*>(v) : std::string();
            };
            record.source = text(9);
            record.excluded = sqlite3_column_int(stmt, 10);
            record.person_name = text(11);
            record.person_no = text(12);
        }
        
        records.push_back(record);
    }
    
    sqlite3_finalize(stmt);
    return records;
}

// 取任务内"去重后"的人脸：仅 is_duplicate=0 的记录，用作点名/比对的基准人脸集，
// 避免同一人被重复采集的多张图重复计入。getFaceRecordsByTask 则返回含重复项的全集。
std::vector<FaceRecord> BusinessDBManager::getUniqueFacesByTask(int task_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<FaceRecord> records;
    if (!initialized_) return records;
    
    const char* sql = "SELECT * FROM face_records WHERE task_id = ? AND is_duplicate = 0;";
    sqlite3_stmt* stmt;
    
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return records;
    }
    
    sqlite3_bind_int(stmt, 1, task_id);
    
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        FaceRecord record;
        record.id = sqlite3_column_int(stmt, 0);
        record.task_id = sqlite3_column_int(stmt, 1);
        
        const void* blob = sqlite3_column_blob(stmt, 2);
        int blob_size = sqlite3_column_bytes(stmt, 2);
        record.feature = blobToFeature(blob, blob_size);
        
        record.original_photo_path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        record.processed_photo_path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        record.face_photo_path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5));
        record.face_index = sqlite3_column_int(stmt, 6);
        record.is_duplicate = sqlite3_column_int(stmt, 7);
        record.similar_to_id = sqlite3_column_int(stmt, 8);
        if (sqlite3_column_count(stmt) > 12) {
            auto text = [stmt](int col) -> std::string {
                const unsigned char* v = sqlite3_column_text(stmt, col);
                return v ? reinterpret_cast<const char*>(v) : std::string();
            };
            record.source = text(9);
            record.excluded = sqlite3_column_int(stmt, 10);
            record.person_name = text(11);
            record.person_no = text(12);
        }
        
        records.push_back(record);
    }
    
    sqlite3_finalize(stmt);
    return records;
}

// 特征向量 <-> blob：把 std::vector<float> 按原始内存字节直接存/取（size/sizeof(float)
// 决定浮点个数）。这是平台相关的裸拷贝，隐含"同机同浮点表示(IEEE754)、同字节序"假设，
// 跨端导入库文件时不可移植；size 非 4 的整数倍时末字节被丢弃（截断对齐）。
std::vector<float> BusinessDBManager::blobToFeature(const void* blob, int size) {
    std::vector<float> feature;
    if (!blob || size == 0) return feature;   // 空/NULL blob 兜底返回空向量，不解引用
    
    int num_floats = size / sizeof(float);
    const float* data = static_cast<const float*>(blob);
    feature.assign(data, data + num_floats);
    
    return feature;
}

// 特征向量 → 裸字节。空向量返回空 blob（bind_blob 传 size=0 是合法的，列会是 0 长度 BLOB
// 而不是 NULL，读回来是空 feature —— 与"没写过特征"在库里区分不开）。
// 与 blobToFeature 一样是 memcpy 语义：隐含同机 IEEE754 + 同字节序，跨端导入不可移植。
std::vector<uint8_t> BusinessDBManager::featureToBlob(const std::vector<float>& feature) {
    std::vector<uint8_t> blob;
    if (feature.empty()) return blob;
    
    const uint8_t* data = reinterpret_cast<const uint8_t*>(feature.data());
    size_t size = feature.size() * sizeof(float);
    blob.assign(data, data + size);
    
    return blob;
}

bool BusinessDBManager::updateFaceRecord(int record_id, const FaceRecord& record) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!initialized_) return false;
    
    const char* sql = R"(
        UPDATE face_records 
        SET original_photo_path = ?, processed_photo_path = ?, 
            face_photo_path = ?, is_duplicate = ?, similar_to_id = ?
        WHERE id = ?;
    )";
    
    sqlite3_stmt* stmt;
    
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    
    sqlite3_bind_text(stmt, 1, record.original_photo_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, record.processed_photo_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, record.face_photo_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 4, record.is_duplicate);
    sqlite3_bind_int(stmt, 5, record.similar_to_id);
    sqlite3_bind_int(stmt, 6, record_id);
    
    bool success = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    
    return success;
}

// ============================================================================
// replaceCancellationData - 原子替换某注销任务的取消照片与匹配结果
// ============================================================================
// "先删后插"必须是原子的：若中途某条 INSERT 失败，不希望库里停在"旧数据已删、
// 新数据未全"的半更新态。故用事务包裹，任一步失败即 rollback() 整体撤销、返回 false。
// 用 BEGIN IMMEDIATE 而非普通 BEGIN：进入事务即申请写锁，避免延迟到第一条写语句
// 才发现锁冲突（SQLITE_BUSY），使加锁失败在 BEGIN 处就能明确报错并提前返回。
// 复用了成员式的 rollback lambda，保证每条失败路径都成对 finalize 当前 stmt 再回滚。
// ============================================================================
bool BusinessDBManager::replaceCancellationData(
    int task_id,
    const std::vector<CancellationPhotoRecord>& photos,
    const std::vector<CancellationMatchRecord>& matches) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!initialized_) return false;

    // 拿写锁的事务起点；失败（含并发写忙）立即返回，不进入后续删插
    if (sqlite3_exec(db_, "BEGIN IMMEDIATE TRANSACTION;", nullptr, nullptr, nullptr) != SQLITE_OK)
        return false;

    auto rollback = [this]() {
        sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
    };

    if (!deleteCancellationDataByTask(task_id)) {
        rollback();
        return false;
    }

    const char* photo_sql = R"(
        INSERT INTO cancellation_photos
        (task_id, original_photo_path, processed_photo_path)
        VALUES (?, ?, ?);
    )";
    sqlite3_stmt* photo_stmt = nullptr;
    if (sqlite3_prepare_v2(db_, photo_sql, -1, &photo_stmt, nullptr) != SQLITE_OK) {
        rollback();
        return false;
    }
    for (const auto& photo : photos) {
        sqlite3_bind_int(photo_stmt, 1, task_id);
        sqlite3_bind_text(photo_stmt, 2, photo.original_photo_path.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(photo_stmt, 3, photo.processed_photo_path.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(photo_stmt) != SQLITE_DONE) {
            sqlite3_finalize(photo_stmt);
            rollback();
            return false;
        }
        sqlite3_reset(photo_stmt);
        sqlite3_clear_bindings(photo_stmt);
    }
    sqlite3_finalize(photo_stmt);

    const char* match_sql = R"(
        INSERT INTO cancellation_matches
        (task_id, registration_record_id, registration_image,
         cancellation_image, similarity, status, source, person_name)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?);
    )";
    sqlite3_stmt* match_stmt = nullptr;
    if (sqlite3_prepare_v2(db_, match_sql, -1, &match_stmt, nullptr) != SQLITE_OK) {
        rollback();
        return false;
    }
    for (const auto& match : matches) {
        sqlite3_bind_int(match_stmt, 1, task_id);
        sqlite3_bind_int(match_stmt, 2, match.registration_record_id);
        sqlite3_bind_text(match_stmt, 3, match.registration_image.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(match_stmt, 4, match.cancellation_image.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(match_stmt, 5, match.similarity);
        sqlite3_bind_int(match_stmt, 6, match.status);
        sqlite3_bind_text(match_stmt, 7, match.source.empty() ? "AI" : match.source.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(match_stmt, 8, match.person_name.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(match_stmt) != SQLITE_DONE) {
            sqlite3_finalize(match_stmt);
            rollback();
            return false;
        }
        sqlite3_reset(match_stmt);
        sqlite3_clear_bindings(match_stmt);
    }
    sqlite3_finalize(match_stmt);

    if (sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        rollback();
        return false;
    }
    return true;
}

// 两张表分别 DELETE（matches 先、photos 后），两条都是自动提交的独立语句、**不在事务里**：
// 中途失败会留下"matches 已删、photos 还在"的半删态。可以接受是因为它只在两处被用到——
// deleteTask()（整个任务都要消失，重删幂等）和 replaceCancellationData()（外面套了
// BEGIN IMMEDIATE，失败整体 ROLLBACK）。单独调它请自己保证调用序。
bool BusinessDBManager::deleteCancellationDataByTask(int task_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!initialized_) return false;

    auto delete_from = [this, task_id](const char* sql) {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
            return false;
        sqlite3_bind_int(stmt, 1, task_id);
        const bool success = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
        return success;
    };

    const bool matches_deleted = delete_from(
        "DELETE FROM cancellation_matches WHERE task_id = ?;");
    const bool photos_deleted = delete_from(
        "DELETE FROM cancellation_photos WHERE task_id = ?;");
    return matches_deleted && photos_deleted;
}

// 这两条注销查询按**列名**SELECT（不像 tasks 那几条用 SELECT *），
// 所以顺序与建表列序无关，改表结构不会错位——新增列时记得同时改这里的列表。
// ORDER BY id 即插入顺序（replaceCancellationData 是按入参数组顺序逐条插的），
// 界面据此回显时可以认为与用户提交的照片顺序一致。
std::vector<CancellationPhotoRecord>
BusinessDBManager::getCancellationPhotosByTask(int task_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<CancellationPhotoRecord> photos;
    if (!initialized_) return photos;

    const char* sql = R"(
        SELECT id, task_id, original_photo_path, processed_photo_path
        FROM cancellation_photos WHERE task_id = ? ORDER BY id;
    )";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return photos;
    sqlite3_bind_int(stmt, 1, task_id);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        CancellationPhotoRecord photo;
        photo.id = sqlite3_column_int(stmt, 0);
        photo.task_id = sqlite3_column_int(stmt, 1);
        photo.original_photo_path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        photo.processed_photo_path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        photos.push_back(std::move(photo));
    }
    sqlite3_finalize(stmt);
    return photos;
}

// 匹配结果全集：status 的三个取值（1 匹配 / 0 未注销 / 2 未登记）都在这里，本层不筛。
// similarity 是 REAL 读回再窄化成 float（库里的 double 精度更高），比对阈值 0.8 的判定
// 在上层做，这里的窄化不影响排序与显示。
std::vector<CancellationMatchRecord>
BusinessDBManager::getCancellationMatchesByTask(int task_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<CancellationMatchRecord> matches;
    if (!initialized_) return matches;

    const char* sql = R"(
        SELECT id, task_id, registration_record_id, registration_image,
               cancellation_image, similarity, status, source, person_name
        FROM cancellation_matches WHERE task_id = ? ORDER BY id;
    )";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return matches;
    sqlite3_bind_int(stmt, 1, task_id);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        CancellationMatchRecord match;
        match.id = sqlite3_column_int(stmt, 0);
        match.task_id = sqlite3_column_int(stmt, 1);
        match.registration_record_id = sqlite3_column_int(stmt, 2);
        match.registration_image = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        match.cancellation_image = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        match.similarity = static_cast<float>(sqlite3_column_double(stmt, 5));
        match.status = sqlite3_column_int(stmt, 6);
        if (const unsigned char* s = sqlite3_column_text(stmt, 7)) match.source = reinterpret_cast<const char*>(s);
        if (const unsigned char* n = sqlite3_column_text(stmt, 8)) match.person_name = reinterpret_cast<const char*>(n);
        matches.push_back(std::move(match));
    }
    sqlite3_finalize(stmt);
    return matches;
}

// type 走 bind 的等值比较（无 LIKE、无大小写折叠——SQLite 的 = 对 TEXT 默认区分大小写，
// 'Registration' 查不出东西且不报错）。type 上没有索引，任务数量级（几十条）无所谓。
std::vector<Task> BusinessDBManager::getTasksByType(const std::string& type) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<Task> tasks;
    if (!initialized_) return tasks;

    const char* sql = "SELECT * FROM tasks WHERE type = ? ORDER BY create_time DESC;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return tasks;
    sqlite3_bind_text(stmt, 1, type.c_str(), -1, SQLITE_TRANSIENT);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        Task task;
        task.id = sqlite3_column_int(stmt, 0);
        task.name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        task.type = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        task.create_time = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        task.folder_path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        task.registered_count = sqlite3_column_int(stmt, 5);
        task.cancelled_count = sqlite3_column_int(stmt, 6);
        task.is_cancelled = sqlite3_column_int(stmt, 7);
        task.parent_task_id = sqlite3_column_int(stmt, 8);
        tasks.push_back(std::move(task));
    }
    sqlite3_finalize(stmt);
    return tasks;
}

// ============================================================================
// replaceEquipmentData - 按 (task_id, phase) 原子替换装备盘点数据
// ============================================================================
// 调用方按"照片数组 + 检测数组"提交，检测项通过下标关联所属照片（不是真实 rowid）。
// 关键：detections[].photo_id 在入参里是 photos 的数组下标(0..N-1)；本函数在事务内
//   先逐条插入 photos 收集真实 rowid 到 photo_ids[]，再插入 detections 时用
//   photo_ids[detection.photo_id] 把"下标"重映射成"真实 equipment_photos.rowid"写入。
//   因此入参 photo_id 越界（<0 或 >=photos.size()）视为脏数据，立即回滚整批而非静默丢框。
// 删除阶段先删 detection 再删 photo：equipment_detections 是二级子表且外键未强制，
//   必须自己按依赖顺序清干净，否则留下指向已删 photo 的孤儿检测行。
// 用 BEGIN IMMEDIATE 提前拿写锁、失败即 ROLLBACK，理由同 replaceCancellationData。
// ============================================================================
bool BusinessDBManager::replaceEquipmentData(
    int task_id, int phase,
    const std::vector<EquipmentPhotoRecord>& photos,
    const std::vector<EquipmentDetectionRecord>& detections) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!initialized_) return false;
    if (sqlite3_exec(db_, "BEGIN IMMEDIATE TRANSACTION;", nullptr, nullptr, nullptr) != SQLITE_OK)
        return false;

    auto rollback = [this]() { sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr); };

    const char* delete_detections =
        "DELETE FROM equipment_detections WHERE photo_id IN "
        "(SELECT id FROM equipment_photos WHERE task_id = ? AND phase = ?);";
    sqlite3_stmt* delete_stmt = nullptr;
    if (sqlite3_prepare_v2(db_, delete_detections, -1, &delete_stmt, nullptr) != SQLITE_OK) {
        rollback();
        return false;
    }
    sqlite3_bind_int(delete_stmt, 1, task_id);
    sqlite3_bind_int(delete_stmt, 2, phase);
    if (sqlite3_step(delete_stmt) != SQLITE_DONE) {
        sqlite3_finalize(delete_stmt);
        rollback();
        return false;
    }
    sqlite3_finalize(delete_stmt);

    const char* delete_photos = "DELETE FROM equipment_photos WHERE task_id = ? AND phase = ?;";
    if (sqlite3_prepare_v2(db_, delete_photos, -1, &delete_stmt, nullptr) != SQLITE_OK) {
        rollback();
        return false;
    }
    sqlite3_bind_int(delete_stmt, 1, task_id);
    sqlite3_bind_int(delete_stmt, 2, phase);
    if (sqlite3_step(delete_stmt) != SQLITE_DONE) {
        sqlite3_finalize(delete_stmt);
        rollback();
        return false;
    }
    sqlite3_finalize(delete_stmt);

    const char* photo_sql =
        "INSERT INTO equipment_photos "
        "(task_id, phase, original_photo_path, processed_photo_path) VALUES (?, ?, ?, ?);";
    const char* detection_sql =
        "INSERT INTO equipment_detections "
        "(photo_id, class_index, label, confidence, x1, y1, x2, y2, source, excluded) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);";
    sqlite3_stmt* photo_stmt = nullptr;
    sqlite3_stmt* detection_stmt = nullptr;
    if (sqlite3_prepare_v2(db_, photo_sql, -1, &photo_stmt, nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db_, detection_sql, -1, &detection_stmt, nullptr) != SQLITE_OK) {
        if (photo_stmt) sqlite3_finalize(photo_stmt);
        if (detection_stmt) sqlite3_finalize(detection_stmt);
        rollback();
        return false;
    }

    std::vector<int> photo_ids;
    photo_ids.reserve(photos.size());
    for (const auto& photo : photos) {
        sqlite3_bind_int(photo_stmt, 1, task_id);
        sqlite3_bind_int(photo_stmt, 2, phase);
        sqlite3_bind_text(photo_stmt, 3, photo.original_photo_path.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(photo_stmt, 4, photo.processed_photo_path.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(photo_stmt) != SQLITE_DONE) {
            sqlite3_finalize(photo_stmt);
            sqlite3_finalize(detection_stmt);
            rollback();
            return false;
        }
        // 记录本行的真实 rowid；下标 i 处存的就是 photos[i] 对应的父行 id，
        // 供下面把"入参下标 photo_id"翻译成真实外键。
        photo_ids.push_back(static_cast<int>(sqlite3_last_insert_rowid(db_)));
        sqlite3_reset(photo_stmt);
        sqlite3_clear_bindings(photo_stmt);
    }
    sqlite3_finalize(photo_stmt);

    for (const auto& detection : detections) {
        // 入参 photo_id 是 photos 下标，越界即脏数据：回滚整批，绝不写错父指向
        if (detection.photo_id < 0 ||
            detection.photo_id >= static_cast<int>(photo_ids.size())) {
            sqlite3_finalize(detection_stmt);
            rollback();
            return false;
        }
        // 下标 → 真实 rowid 的重映射（本函数的核心正确性所在）
        sqlite3_bind_int(detection_stmt, 1, photo_ids[detection.photo_id]);
        sqlite3_bind_int(detection_stmt, 2, detection.class_index);
        sqlite3_bind_text(detection_stmt, 3, detection.label.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(detection_stmt, 4, detection.confidence);
        sqlite3_bind_int(detection_stmt, 5, detection.x1);
        sqlite3_bind_int(detection_stmt, 6, detection.y1);
        sqlite3_bind_int(detection_stmt, 7, detection.x2);
        sqlite3_bind_int(detection_stmt, 8, detection.y2);
        sqlite3_bind_text(detection_stmt, 9, detection.source.empty() ? "AI" : detection.source.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(detection_stmt, 10, detection.excluded);
        if (sqlite3_step(detection_stmt) != SQLITE_DONE) {
            sqlite3_finalize(detection_stmt);
            rollback();
            return false;
        }
        sqlite3_reset(detection_stmt);
        sqlite3_clear_bindings(detection_stmt);
    }
    sqlite3_finalize(detection_stmt);

    if (sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        rollback();
        return false;
    }
    return true;
}

// phase 必传：登记(0)与注销(1)两阶段共用同一个 task_id，不带 phase 会把两次盘点混成一堆。
// 返回的 photo.id 就是真实 rowid，可直接喂给 getEquipmentDetectionsByPhoto()
// （入库时入参那个"数组下标"已经被 replaceEquipmentData 重映射过，两者不是一个东西）。
std::vector<EquipmentPhotoRecord>
BusinessDBManager::getEquipmentPhotosByTask(int task_id, int phase) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<EquipmentPhotoRecord> photos;
    if (!initialized_) return photos;
    const char* sql =
        "SELECT id, task_id, phase, original_photo_path, processed_photo_path "
        "FROM equipment_photos WHERE task_id = ? AND phase = ? ORDER BY id;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return photos;
    sqlite3_bind_int(stmt, 1, task_id);
    sqlite3_bind_int(stmt, 2, phase);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        EquipmentPhotoRecord photo;
        photo.id = sqlite3_column_int(stmt, 0);
        photo.task_id = sqlite3_column_int(stmt, 1);
        photo.phase = sqlite3_column_int(stmt, 2);
        photo.original_photo_path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        photo.processed_photo_path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        photos.push_back(std::move(photo));
    }
    sqlite3_finalize(stmt);
    return photos;
}

// 按父行取检测框：坐标是入库时那份**原图像素空间**的整数（AI 侧已换算过），本层不再缩放。
// 一次盘点一张图一次查询，界面回显时是 N+1 次 SELECT（照片数 × 1）——量级几十张可接受，
// 要做批量渲染时在这里换成按 task 一次 JOIN 取回，别在调用方循环里加 SQL。
std::vector<EquipmentDetectionRecord>
BusinessDBManager::getEquipmentDetectionsByPhoto(int photo_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<EquipmentDetectionRecord> detections;
    if (!initialized_) return detections;
    const char* sql =
        "SELECT id, photo_id, class_index, label, confidence, x1, y1, x2, y2, source, excluded "
        "FROM equipment_detections WHERE photo_id = ? ORDER BY id;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return detections;
    sqlite3_bind_int(stmt, 1, photo_id);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        EquipmentDetectionRecord detection;
        detection.id = sqlite3_column_int(stmt, 0);
        detection.photo_id = sqlite3_column_int(stmt, 1);
        detection.class_index = sqlite3_column_int(stmt, 2);
        detection.label = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        detection.confidence = static_cast<float>(sqlite3_column_double(stmt, 4));
        detection.x1 = sqlite3_column_int(stmt, 5);
        detection.y1 = sqlite3_column_int(stmt, 6);
        detection.x2 = sqlite3_column_int(stmt, 7);
        detection.y2 = sqlite3_column_int(stmt, 8);
        if (const unsigned char* s = sqlite3_column_text(stmt, 9)) detection.source = reinterpret_cast<const char*>(s);
        detection.excluded = sqlite3_column_int(stmt, 10);
        detections.push_back(std::move(detection));
    }
    sqlite3_finalize(stmt);
    return detections;
}

// 删除整个任务的装备数据：必须"先子后父"——先用子查询删光该 task 所有 photo 下的
// detections，再删 photos。若删反顺序，detections 的 photo_id 子查询已无父行可匹配，
// 会残留孤儿检测记录（外键 CASCADE 未启用，不会自动清理）。注意本函数跨 phase 全删。
bool BusinessDBManager::deleteEquipmentDataByTask(int task_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!initialized_) return false;
    const char* detection_sql =
        "DELETE FROM equipment_detections WHERE photo_id IN "
        "(SELECT id FROM equipment_photos WHERE task_id = ?);";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, detection_sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_int(stmt, 1, task_id);
    bool success = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    if (!success) return false;

    const char* photo_sql = "DELETE FROM equipment_photos WHERE task_id = ?;";
    if (sqlite3_prepare_v2(db_, photo_sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_int(stmt, 1, task_id);
    success = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return success;
}

int BusinessDBManager::countTask(const std::string &plan, bool person, bool after)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!initialized_ || plan.empty()) return -1;
    sqlite3_stmt *stmt = nullptr;
    // 工前复点保留旧快照，只有新结果确认入库才替换有效基准。
    if (!after) return allowsStage(plan, "PRE_WORK") ? 0 : -1;
    const char *sql = R"(SELECT h.phase,o.local_task FROM pad_count_history h
        LEFT JOIN pad_count_origin o ON o.history_id=h.id
        WHERE h.plan=? AND h.type=? AND h.phase='BEFORE' ORDER BY h.updated_ms DESC,h.id DESC LIMIT 1)";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, plan.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, person ? "PERSON" : "TOOL", -1, SQLITE_STATIC);
    const int rc = sqlite3_step(stmt);
    int task = -1;
    if (rc == SQLITE_ROW && sqlite3_column_int(stmt,1) > 0 &&
        std::string(reinterpret_cast<const char *>(sqlite3_column_text(stmt,0))) == "BEFORE")
        task = sqlite3_column_int(stmt,1);
    sqlite3_finalize(stmt);
    return task;
}

bool BusinessDBManager::allowsStage(const std::string &plan, const std::string &stage)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!initialized_ || plan.empty()) return false;
    sqlite3_stmt *stmt = nullptr;
    const char *sql = R"(SELECT
        COUNT(DISTINCT CASE WHEN phase='BEFORE' THEN type END),
        COUNT(DISTINCT CASE WHEN phase='AFTER' THEN type END)
        FROM pad_count_history WHERE plan=? AND type IN ('PERSON','TOOL'))";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, plan.c_str(), -1, SQLITE_TRANSIENT);
    bool allowed = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const int after = sqlite3_column_int(stmt,1);
        const bool before = sqlite3_column_int(stmt,0) == 2;
        allowed = stage == "PRE_WORK" ? after == 0 :
                  before && (stage == "MONITORING" ||
                             stage == "POST_WORK" || (stage == "CHECKOUT" && after == 2));
    }
    sqlite3_finalize(stmt);
    return allowed;
}

std::string BusinessDBManager::workflowStage(const std::string &plan)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    sqlite3_stmt *stmt = nullptr;
    std::string saved;
    if (initialized_ && sqlite3_prepare_v2(db_, "SELECT stage FROM plan_workflow WHERE plan=?", -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, plan.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW)
            saved = reinterpret_cast<const char *>(sqlite3_column_text(stmt,0));
        sqlite3_finalize(stmt);
    }
    if (!saved.empty() && allowsStage(plan,saved)) return saved;
    // 旧版未存阶段，已有工后记录的任务不能再改工前基准。
    return !allowsStage(plan,"PRE_WORK") && allowsStage(plan,"POST_WORK") ? "POST_WORK" : "PRE_WORK";
}

bool BusinessDBManager::saveWorkflowStage(const std::string &plan, const std::string &stage)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!allowsStage(plan,stage)) return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "INSERT OR REPLACE INTO plan_workflow(plan,stage) VALUES(?,?)", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, plan.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, stage.c_str(), -1, SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool BusinessDBManager::savePadCount(const std::string &metadata, const std::function<bool()> &save)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    uploadMetadata_ = metadata;
    struct Clear { std::string &text; ~Clear() { text.clear(); } } clear{uploadMetadata_};
    return save();
}
