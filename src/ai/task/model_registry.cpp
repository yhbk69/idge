// ============================================================================
// ModelRegistry.cpp - 模型库注册表实现
// ============================================================================
//
// 库目录结构（每个模型一个子目录，目录名即 id）：
//   model/library/
//     ├── yolo11n-ppe/
//     │     ├── model.rknn
//     │     ├── labels.txt     # 一行一类，行序 = 模型输出的 cls_id
//     │     └── meta.json      # 元数据，缺失时扫描自动生成
//     └── ...
//
// meta.json 字段（与 plan/model_management.md §一"meta.json 字段"对齐）：
//   id / display_name / family / task / num_classes / classes /
//   input_size [w,h] / quant / version / sha256 / notes
//
// ============================================================================

#include "model_registry.h"
#include "ConfigManager.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QDate>
#include <QDateTime>
#include <QRegularExpression>
#include <QTextStream>
#include <QDebug>

#include <algorithm>
#include <cstdio>   // ::rename()：覆盖已存在目标的原子替换（QFile::rename 不肯覆盖）

// 库内固定文件名
static const char *kModelFile = "model.rknn";
static const char *kLabelFile = "labels.txt";
static const char *kMetaFile  = "meta.json";

// ============================================================================
// 单例
// ============================================================================
ModelRegistry &ModelRegistry::instance()
{
    static ModelRegistry reg;
    return reg;
}

// ============================================================================
// 计算文件 sha256（流式读取，4.2~22MB 的 rknn 无压力）
// ============================================================================
static QString fileSha256(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QString();
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&f))
        return QString();
    return QString::fromLatin1(hash.result().toHex());
}

// ============================================================================
// 读取 labels.txt → 类别列表（去空行、去行尾注释）
// ============================================================================
static QStringList readLabelLines(const QString &labelPath)
{
    QStringList classes;
    QFile f(labelPath);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return classes;
    QTextStream ts(&f);
    while (!ts.atEnd()) {
        QString line = ts.readLine().trimmed();
        if (!line.isEmpty())
            classes.append(line);
    }
    return classes;
}

// ============================================================================
// 从目录名猜 family/task，如 "yolo11n-helmet" → family=yolo11, task=helmet
// ============================================================================
static void guessFamilyTask(const QString &id, QString &family, QString &task)
{
    static const QRegularExpression reFamily("^(yolo[0-9]+[a-z]?)");
    const QRegularExpressionMatch m = reFamily.match(id);
    if (family.isEmpty() && m.hasMatch())
        family = m.captured(1);
    const int dash = id.indexOf('-');
    if (task.isEmpty() && dash >= 0)
        task = id.mid(dash + 1);
    if (task.isEmpty())
        task = QStringLiteral("detection");
}

// ============================================================================
// meta.json → ModelMeta（字段缺失时给兜底值）
// ============================================================================
static ModelMeta parseMetaJson(const QJsonObject &o, const QString &id, const QString &dir)
{
    ModelMeta m;
    m.id = id;
    m.dir = dir;
    m.displayName = o["display_name"].toString(id);
    m.family = o["family"].toString();
    m.task = o["task"].toString();
    m.classes = [&] {
        QStringList list;
        for (const auto &v : o["classes"].toArray()) list.append(v.toString());
        return list;
    }();
    m.numClasses = o["num_classes"].toInt(m.classes.size());
    const QJsonArray size = o["input_size"].toArray();
    if (size.size() >= 2) {
        m.inputWidth = size[0].toInt(640);
        m.inputHeight = size[1].toInt(640);
    }
    m.quant = o["quant"].toString();
    m.version = o["version"].toString();
    m.sha256 = o["sha256"].toString();
    m.notes = o["notes"].toString();
    guessFamilyTask(id, m.family, m.task);  // meta 缺字段时用目录名兜底
    return m;
}

// ============================================================================
// 扫描库目录，重建注册表
// ============================================================================
// 审计 P2-18：先建临时表、扫完后持锁一次性 swap。旧实现先 entries_.clear()
// 再逐目录重新加锁插入——热更新/回滚触发的 rescan 期间（逐模型 sha256，可达
// 秒级），解码线程的查询会看到空表或半库，通道瞬时无模型、阈值回落。
int ModelRegistry::rescan(const QString &libraryDir)
{
    QHash<QString, ModelMeta> next;

    QDir lib(libraryDir);
    if (lib.exists()) {
        const QFileInfoList dirs = lib.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo &d : dirs) {
            const QString dirPath = d.absoluteFilePath();
            if (QFile::exists(dirPath + "/" + kModelFile)) {
                const ModelMeta m = parseEntryDir(dirPath);
                if (!m.id.isEmpty()) next.insert(m.id, m);
                continue;
            }
            // "权重放进库目录却看不见"的头号原因是文件名没按约定写成 model.rknn，以前静默跳过。
            // 判定收窄到"有 labels.txt 且恰好一个 .rknn"：这样 ppocrv4-ocr 那种多权重目录
            // （det.rknn + rec.rknn，本就不走单模型约定）不会天天报假警告。
            const QStringList stray = QDir(dirPath).entryList({QStringLiteral("*.rknn")}, QDir::Files);
            if (stray.size() == 1 && stray.first() != QString(QLatin1String(kModelFile))
                && QFile::exists(dirPath + "/" + kLabelFile)) {
                qWarning() << "[ModelRegistry] 未收录" << d.fileName() << ": 目录里的权重叫"
                           << stray.first() << "，单模型库约定文件名固定为" << kModelFile
                           << "，请改名后重启（否则该模型不会出现在模型列表里）";
            }
        }
    } else {
        qInfo() << "[ModelRegistry] 模型库目录不存在:" << libraryDir;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    entries_.swap(next);
    QStringList ids;
    for (auto it = entries_.constBegin(); it != entries_.constEnd(); ++it)
        ids.append(it.key());
    qInfo() << "[ModelRegistry] 已收录" << entries_.size() << "个模型:" << ids.join(", ");
    return entries_.size();
}

ModelMeta ModelRegistry::parseEntryDir(const QString &dirPath) const
{
    // 由 rescan()/importModel() 在持锁外调用；此处只解析，不写 entries_
    QFileInfo dirInfo(dirPath);
    const QString id = dirInfo.fileName();
    const QString modelFile = dirPath + "/" + kModelFile;
    const QString labelFile = dirPath + "/" + kLabelFile;
    const QString metaFile = dirPath + "/" + kMetaFile;

    ModelMeta m;
    m.id = id;
    m.dir = dirInfo.absoluteFilePath();

    QFile mf(metaFile);
    if (mf.open(QIODevice::ReadOnly)) {
        const QJsonDocument doc = QJsonDocument::fromJson(mf.readAll());
        mf.close();
        if (doc.isObject()) {
            m = parseMetaJson(doc.object(), id, dirInfo.absoluteFilePath());
        }
    }

    // labels.txt 始终以库内实际文件为准（meta 里的 classes 可能过期）
    const QStringList labels = readLabelLines(labelFile);
    if (!labels.isEmpty() && labels != m.classes) {
        m.classes = labels;
        m.numClasses = labels.size();
    } else if (m.numClasses == 0) {
        m.numClasses = m.classes.size();
    }

    // sha256 缺失则补算（同时用于 importModel 去重）
    if (m.sha256.isEmpty())
        m.sha256 = fileSha256(modelFile);

    if (m.displayName.isEmpty())
        m.displayName = id;
    guessFamilyTask(id, m.family, m.task);

    // meta.json 缺失或字段有更新时回写，方便人工查看/修订
    const bool metaMissingOrStale = !QFileInfo::exists(metaFile);
    if (metaMissingOrStale) {
        QJsonObject o;
        o["id"] = m.id;
        o["display_name"] = m.displayName;
        o["family"] = m.family;
        o["task"] = m.task;
        o["num_classes"] = m.numClasses;
        QJsonArray cls;
        for (const auto &c : m.classes) cls.append(c);
        o["classes"] = cls;
        o["input_size"] = QJsonArray{m.inputWidth, m.inputHeight};
        o["quant"] = m.quant;
        o["version"] = m.version.isEmpty() ? QDate::currentDate().toString("yyyy-MM-dd") : m.version;
        o["sha256"] = m.sha256;
        o["notes"] = m.notes;
        QFile out(metaFile);
        if (out.open(QIODevice::WriteOnly)) {
            out.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
            out.close();
        }
    }

    return m;
}

// ============================================================================
// 查询接口
// ============================================================================
QStringList ModelRegistry::ids() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    QStringList list = entries_.keys();
    std::sort(list.begin(), list.end());
    return list;
}

bool ModelRegistry::contains(const QString &id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.contains(id);
}

ModelMeta ModelRegistry::meta(const QString &id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.value(id);
}

QString ModelRegistry::modelPath(const QString &id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.constFind(id);
    if (it == entries_.constEnd()) return QString();
    return it->dir + "/" + kModelFile;
}

QString ModelRegistry::labelPath(const QString &id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.constFind(id);
    if (it == entries_.constEnd()) return QString();
    return it->dir + "/" + kLabelFile;
}

QString ModelRegistry::displayName(const QString &id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.constFind(id);
    if (it == entries_.constEnd()) return id;
    return it->displayName.isEmpty() ? id : it->displayName;
}

QString ModelRegistry::findIdByModelFile(const QString &path) const
{
    if (path.trimmed().isEmpty()) return QString();
    const QString want = QFileInfo(path).absoluteFilePath();
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = entries_.constBegin(); it != entries_.constEnd(); ++it) {
        if (QFileInfo(it->dir + "/" + kModelFile).absoluteFilePath() == want)
            return it.key();
    }
    return QString();
}

// ============================================================================
// 导入外部模型（sha256 去重）
// ============================================================================
bool ModelRegistry::importModel(const QString &srcRknnPath, const QString &srcLabelPath,
                                const QString &id, QString &errorMsg, QString *registeredId)
{
    static const QRegularExpression reId("^[a-z0-9][a-z0-9_-]{0,62}$");
    if (!reId.match(id).hasMatch()) {
        errorMsg = QStringLiteral("模型 id 需为小写字母/数字/-/_，且以字母数字开头");
        return false;
    }
    const QFileInfo srcInfo(srcRknnPath);
    if (!srcInfo.exists() || !srcInfo.isFile()) {
        errorMsg = QStringLiteral("模型文件不存在: %1").arg(srcRknnPath);
        return false;
    }

    const QString sha = fileSha256(srcRknnPath);
    if (sha.isEmpty()) {
        errorMsg = QStringLiteral("无法读取模型文件: %1").arg(srcRknnPath);
        return false;
    }

    // 去重：库内已有同内容模型则不复制，直接返回既有 id
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = entries_.constBegin(); it != entries_.constEnd(); ++it) {
            if (it->sha256 == sha) {
                if (registeredId) *registeredId=it.key();
                errorMsg = QStringLiteral("库内已有相同模型: %1").arg(it.key());
                return true;
            }
        }
    }

    QDir lib("model/library");
    if (!lib.exists() && !lib.mkpath(".")) {
        errorMsg = QStringLiteral("无法创建 model/library 目录");
        return false;
    }
    const QString dstDir = lib.absoluteFilePath(id);
    if (QDir(dstDir).exists()) {
        errorMsg = QStringLiteral("模型 id 已存在: %1").arg(id);
        return false;
    }
    if (!QDir().mkpath(dstDir)) {
        errorMsg = QStringLiteral("无法创建模型目录: %1").arg(dstDir);
        return false;
    }

    // 半途失败清理（P3-18/19 附带）：以前复制失败直接 return，dstDir 里留着
    // 空壳/半份 model.rknn——下次 rescan 命中"labels.txt + 单个 .rknn"会报假警告，
    // 且同 id 重导永远撞"模型 id 已存在"，现场只能手删目录。
    auto failCleanup = [&](const QString &msg) {
        errorMsg = msg;
        QDir(dstDir).removeRecursively();
        return false;
    };

    if (!QFile::copy(srcRknnPath, dstDir + "/" + kModelFile)) {
        return failCleanup(QStringLiteral("复制模型文件失败"));
    }
    if (!srcLabelPath.isEmpty()) {
        if (!QFile::copy(srcLabelPath, dstDir + "/" + kLabelFile)) {
            return failCleanup(QStringLiteral("复制标签文件失败"));
        }
    } else {
        QFile empty(dstDir + "/" + kLabelFile);
        empty.open(QIODevice::WriteOnly);
        empty.close();
    }

    const ModelMeta m = parseEntryDir(dstDir);
    if (registeredId) *registeredId=m.id;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.insert(m.id, m);
    }
    return true;
}

// ============================================================================
// 引用计数：有多少通道的模型列表用到了这个库模型
// ============================================================================
// V2 里配置不再存路径，通道直接按库目录名引用模型，所以计数是一次列表匹配，
// 不需要 findIdByModelFile 反查（那个函数仍保留给迁移与旧数据兼容用）。
// ============================================================================
int ModelRegistry::referenceCount(const QString &id) const
{
    return ConfigManager::instance().modelParamUsers(id).size();
}

// ============================================================================
// 从库中移除模型（移入 model/.trash/，不做物理删除）
// ============================================================================
bool ModelRegistry::deleteModel(const QString &id, QString &errorMsg)
{
    const ModelMeta m = meta(id);
    if (m.id.isEmpty()) {
        errorMsg = QStringLiteral("模型不存在: %1").arg(id);
        return false;
    }
    for (const auto &task : {"count_face_detect","count_face_match","count_tools","fence_depth","fence_person"}) {
        if (ConfigManager::instance().taskModel(task)==id) {
            errorMsg=QStringLiteral("模型已绑定到%1").arg(ConfigManager::taskDisplayName(task));
            return false;
        }
    }
    // 被通道引用 → 拒绝。报错里直接列出通道号（UI 显示 1~4，内部 0-based），
    // 省得现场再去设置页一个个翻。
    const QList<int> users = ConfigManager::instance().modelParamUsers(id);
    if (!users.isEmpty()) {
        QStringList chs;
        for (int ch : users) chs.append(QString::number(ch + 1));
        errorMsg = QStringLiteral("模型被通道 %1 引用，请先在对应通道的模型列表中解除引用")
                       .arg(chs.join(QStringLiteral("/")));
        return false;
    }
    // 只在参数表里挂着、没有任何通道引用，也拒绝：悬空定义会让人以为这模型还在用。
    if (ConfigManager::instance().modelParamKeys().contains(id)) {
        errorMsg = QStringLiteral("模型仍在模型参数表中定义，请先删除该条目");
        return false;
    }

    // 移入回收目录（library 之外，rescan 不会扫到），带时间戳防重名
    const QString trashDir = QStringLiteral("model/.trash");
    if (!QDir().mkpath(trashDir)) {
        errorMsg = QStringLiteral("无法创建回收目录: %1").arg(trashDir);
        return false;
    }
    const QString dst = trashDir + "/" + id + "-"
                        + QDateTime::currentDateTime().toString("yyyyMMdd-hhmmss");
    if (!QFile::rename(m.dir, QFileInfo(dst).absoluteFilePath())) {
        errorMsg = QStringLiteral("移动模型目录失败: %1").arg(m.dir);
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.remove(id);
    }
    return true;
}

// ============================================================================
// 版本留存与回滚（2026-11-06 加）
// ============================================================================
// 归档根 = data/model_versions/<id>/<版本号>/，每个归档目录里是那一版的
// model.rknn + labels.txt + meta.json 三份。为什么不在 model/ 下面：那是 CMake
// 软链进 git 工作树的目录，写进去等于把仓库搞脏，而且换构建目录就找不到归档。
// 版本号取 meta.json 的 version（入库日期）；同一天二次入库时归档目录名加 -2/-3，
// 因为"版本号"是给人看的，唯一性由目录名保证。
// ----------------------------------------------------------------------------
namespace {

/// 版本号 → 目录名。只留 [字母数字._-]，其余换 '_'：version 是 meta.json 里
/// 可以手填的串，带斜杠或 ".." 的话就直接拼出越界路径了。
QString versionDirName(const QString &version)
{
    QString out;
    out.reserve(version.size());
    for (const QChar c : version) {
        out.append((c.isLetterOrNumber() || c == QLatin1Char('.') || c == QLatin1Char('_')
                    || c == QLatin1Char('-')) ? c : QLatin1Char('_'));
    }
    if (out.isEmpty())
        out = QStringLiteral("unknown");
    // 开头的点也要换掉：以 '.' 开头的目录在 Unix 上是隐藏项，而 archivedVersions()
    // 的 entryList 没带 QDir::Hidden —— 症状是"这份归档写进去了，但回滚列表里永远看不到"。
    while (out.startsWith(QLatin1Char('.')))
        out[0] = QLatin1Char('_');
    return out;
}

/// 把 model/library/<id>/ 现役那份复制进归档，返回归档目录名；失败返回空串并填 err。
QString archiveCurrentEntry(const QString &id, const QString &version, QString *err)
{
    const QString srcDir = QStringLiteral("model/library/") + id;
    if (!QFileInfo::exists(srcDir + "/" + kModelFile)) {
        if (err) *err = QStringLiteral("库里没有该模型的权重文件，无法归档");
        return QString();
    }
    QDir parent(ModelRegistry::versionsRoot() + "/" + id);
    if (!parent.mkpath(QStringLiteral("."))) {
        if (err) *err = QStringLiteral("归档目录建不出来: %1").arg(parent.absolutePath());
        return QString();
    }
    const QString base = versionDirName(version.isEmpty()
                                            ? QDate::currentDate().toString("yyyy-MM-dd")
                                            : version);
    QString name = base;
    for (int dup = 2; QFileInfo::exists(parent.absoluteFilePath(name)); ++dup)
        name = base + QStringLiteral("-%1").arg(dup);
    const QString dst = parent.absoluteFilePath(name);
    if (!QDir().mkpath(dst)) {
        if (err) *err = QStringLiteral("归档目录建不出来: %1").arg(dst);
        return QString();
    }
    if (!QFile::copy(srcDir + "/" + kModelFile, dst + "/" + kModelFile)) {
        if (err) *err = QStringLiteral("归档权重失败: %1").arg(dst);
        return QString();
    }
    // labels.txt / meta.json 可能不存在（空标签的库外模型），存在才拷
    for (const char *extra : {kLabelFile, kMetaFile}) {
        if (QFileInfo::exists(srcDir + "/" + extra))
            QFile::copy(srcDir + "/" + extra, dst + "/" + extra);
    }
    return name;
}

/// 把一个文件"原子地"放进 model/library/<id>/<name>：先写同目录的 .new，再 rename 覆盖。
/// 为什么不是 remove + copy：那中间库里那份权重是**不存在**的，而 copy 失败（磁盘满、
/// 源被别的进程占着读到一半）就留下一个被通道引用、却加载不了的模型 —— 现场只能重装。
/// 同目录 rename 在同一文件系统上是原子的，读侧最坏拿到旧版或新版，不会拿到半个。
bool placeFileAtomically(const QString &srcPath, const QString &dstPath, QString *err)
{
    const QString tmp = dstPath + QStringLiteral(".new");
    QFile::remove(tmp);                       // 上一次的残留（失败路径留下的）
    if (!QFile::copy(srcPath, tmp)) {
        if (err) *err = QStringLiteral("写入临时文件失败: %1").arg(tmp);
        return false;
    }
    // ⚠ 这里不能用 QFile::rename：Qt 的语义是"目标已存在就失败"（它自己先查了一遍），
    // 而覆盖现役那份正是本函数的目的。用 POSIX ::rename()：同目录内是原子替换，
    // 读侧要么拿到旧版要么拿到新版，永远不会拿到"没有"或半个。
    if (::rename(QFile::encodeName(tmp).constData(),
                 QFile::encodeName(dstPath).constData()) != 0) {
        QFile::remove(tmp);
        if (err) *err = QStringLiteral("替换文件失败: %1").arg(dstPath);
        return false;
    }
    return true;
}

/// 用归档目录里那份覆盖 model/library/<id>/。
bool replaceEntryFrom(const QString &id, const QString &fromDir, QString *err)
{
    const QString dstDir = QStringLiteral("model/library/") + id;
    if (!placeFileAtomically(fromDir + "/" + kModelFile, dstDir + "/" + kModelFile, err))
        return false;
    if (QFileInfo::exists(fromDir + "/" + kLabelFile)
            && !placeFileAtomically(fromDir + "/" + kLabelFile, dstDir + "/" + kLabelFile, err))
        return false;
    return true;
}

/// 改 meta.json 的 version/sha256 两个字段（其余字段原样留着，人工写进 notes 的东西不能丢）
void stampMetaVersion(const QString &id, const QString &version)
{
    const QString metaPath = QStringLiteral("model/library/") + id + "/" + kMetaFile;
    QJsonObject o;
    QFile f(metaPath);
    if (f.open(QIODevice::ReadOnly)) {
        const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
        if (doc.isObject()) o = doc.object();
        f.close();
    }
    o["id"] = id;
    o["version"] = version;
    o["sha256"] = fileSha256(QStringLiteral("model/library/") + id + "/" + kModelFile);
    QFile out(metaPath);
    if (out.open(QIODevice::WriteOnly)) {
        out.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
        out.close();
    }
}

}  // namespace

QString ModelRegistry::versionsRoot()
{
    return QStringLiteral("data/model_versions");
}

QStringList ModelRegistry::archivedVersions(const QString &id) const
{
    QDir dir(versionsRoot() + "/" + id);
    if (!dir.exists())
        return QStringList();
    // QDir::Time：新→旧。设置页那个下拉就按这个顺序列，第一条就是"上一次"。
    return dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Time);
}

bool ModelRegistry::updateModel(const QString &id, const QString &srcRknnPath,
                                const QString &srcLabelPath, QString &errorMsg)
{
    ensureScanned();
    const ModelMeta m = meta(id);
    if (m.id.isEmpty()) {
        errorMsg = QStringLiteral("库里没有 id %1，请走「导入模型」").arg(id);
        return false;
    }
    const QFileInfo srcInfo(srcRknnPath);
    if (!srcInfo.exists() || !srcInfo.isFile()) {
        errorMsg = QStringLiteral("模型文件不存在: %1").arg(srcRknnPath);
        return false;
    }
    const QString sha = fileSha256(srcRknnPath);
    if (sha.isEmpty()) {
        errorMsg = QStringLiteral("无法读取模型文件: %1").arg(srcRknnPath);
        return false;
    }
    if (sha == m.sha256) {
        // 内容一模一样：不归档也不写盘，省得每点一次"更新"就凭空多一条归档版本，
        // 现场看到的版本列表就成了噪声。
        errorMsg = QStringLiteral("与现役那份是同一个文件，未改动");
        return true;
    }

    const QString archived = archiveCurrentEntry(id, m.version, &errorMsg);
    if (archived.isEmpty())
        return false;

    const QString dstDir = QStringLiteral("model/library/") + id;
    if (!placeFileAtomically(srcRknnPath, dstDir + "/" + kModelFile, &errorMsg)) {
        errorMsg = QStringLiteral("写入新权重失败（旧版已归档为 %1，库内那份未动）: %2")
                       .arg(archived, errorMsg);
        return false;
    }
    if (!srcLabelPath.isEmpty()
            && !placeFileAtomically(srcLabelPath, dstDir + "/" + kLabelFile, &errorMsg)) {
        errorMsg = QStringLiteral("标签写入失败（权重已换，旧版归档为 %1）: %2")
                       .arg(archived, errorMsg);
        return false;
    }

    const QString newVersion = QDate::currentDate().toString("yyyy-MM-dd");
    stampMetaVersion(id, newVersion);
    rescan();
    qInfo().noquote() << "[ModelRegistry] 已更新模型" << id << "新版本" << newVersion
                      << "旧版本归档为" << archived;
    return true;
}

bool ModelRegistry::rollbackModel(const QString &id, const QString &version, QString &errorMsg)
{
    ensureScanned();
    const ModelMeta m = meta(id);
    if (m.id.isEmpty()) {
        errorMsg = QStringLiteral("库里没有 id %1").arg(id);
        return false;
    }
    const QString srcDir = versionsRoot() + "/" + id + "/" + versionDirName(version);
    if (!QFileInfo::exists(srcDir + "/" + kModelFile)) {
        errorMsg = QStringLiteral("归档里没有 %1 的 %2 版本").arg(id, version);
        return false;
    }
    // 现役那份也归档：回滚因此是可逆的，滚错了还能从版本列表里选回来
    const QString archived = archiveCurrentEntry(id, m.version, &errorMsg);
    if (archived.isEmpty())
        return false;

    if (!replaceEntryFrom(id, srcDir, &errorMsg))
        return false;

    // 版本号沿用归档目录名（带 -2/-3 的那种也照原样），这样"meta 里的 version"
    // 与"归档目录名"永远能对上，回滚列表里看到的和库里的不会是两份东西。
    stampMetaVersion(id, versionDirName(version));
    rescan();
    qInfo().noquote() << "[ModelRegistry] 已回滚模型" << id << "到" << versionDirName(version)
                      << "，回滚前的那份归档为" << archived;
    return true;
}

// ============================================================================
// 首次使用前自动扫描（decoder 构造早于主窗口，调用方无需手动 rescan）
// ============================================================================
void ModelRegistry::ensureScanned()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (scanned_)
            return;
        scanned_ = true;  // 先置位再扫描；扫描失败也不重试，等待显式 rescan()
    }
    rescan();
}

// ============================================================================
// 单通道级联槽位解析（decoder/UI 共用）
// ============================================================================
// 返回**只含可用槽位**的有序列表，下标即紧凑槽位号 = TaskConfig.result_id
// = 画框上的 M{n+1} = 报警限流键里的槽位段。
// 悬空引用（通道写了库里没有的模型）不占位：若占位，通道列表中间删掉一个模型
// 会让后面所有槽位的 result_id 集体挪号，现场看到的 M2/M3 标号跟着抖。
QList<ResolvedSlot> ModelRegistry::resolveChannelSlots(int ch)
{
    instance().ensureScanned();
    ConfigManager &cfg = ConfigManager::instance();

    QList<ResolvedSlot> resolved;
    // 通道有效槽位 = 流功能 → 任务 → 模型（报警类别来自任务，不是模型）。
    // 明火监测(fire)与动火看护(fire_guard)可能共用同一个火模型：前者给该槽位 alarm_class
    // fire/smoke（普通检测报警），后者只把该槽位当触发源，最终报警是 fire_no_watcher。
    const QList<ConfigManager::ChannelSlotPlan> plan = cfg.channelSlotPlan(ch);
    for (const ConfigManager::ChannelSlotPlan &slot : plan) {
        const QString &libId = slot.modelId;
        if (!instance().contains(libId)) {
            qWarning() << "[ModelRegistry] 通道" << ch << "引用的模型不在库中，该槽位跳过:"
                       << libId << QStringLiteral("（请在『模型库』导入 model/library/%1/model.rknn，或到『任务模型』改绑其它模型）").arg(libId);
            continue;
        }
        ResolvedSlot s;
        s.libId = libId;
        s.modelPath = instance().modelPath(libId);  // 绝对路径，给加载器用
        const VideoModelParam param = cfg.modelParam(libId);
        s.alarmClasses = slot.alarmClasses;         // 空 = 只画框/只供规则，不产普通检测报警
        // 标签优先级：参数表显式 label（库外标签文件的逃生口）> 库内 labels.txt
        s.labelPath = param.label.isEmpty() ? instance().labelPath(libId) : param.label;
        if (!QFile::exists(s.labelPath)) {
            qWarning() << "[ModelRegistry] 通道" << ch << "标签文件读不到，回落库内默认:" << s.labelPath;
            s.labelPath = instance().labelPath(libId);
        }
        // ===== 置信度回落链：每模型覆盖 → 全局 detect.conf_threshold → 0.25 =====
        // 走 resolveConfThreshold()，本函数与解码器兜底槽/模型测试/盘点共用同一条链。
        s.confThreshold = resolveConfThreshold(libId);
        s.nmsThreshold = resolveNmsThreshold();
        resolved.append(s);
    }
    return resolved;
}

// ============================================================================
// 阈值回落链（唯一实现处）
// ============================================================================
// 下限夹在这里而不是夹在 ConfigManager 的 getter 里，是因为配置文件也是用户输入：
// 手改一个 0 进去同样要拦住——量化模型把阈值打到 u8 网格上比较，阈值归 0 会让
// score_sum 预筛整体失效、候选爆到上限，接着是 O(N²) 的 NMS，推断线程卡死、
// 画面冻住，而且没有任何看门狗会把它拉起来（OBJ_NUMB_MAX_SIZE 只截输出，不救线程）。
float ModelRegistry::resolveConfThreshold(const QString &libId)
{
    ConfigManager &cfg = ConfigManager::instance();
    const float override_ = cfg.modelConfThreshold(libId);   // 负数 = 未配置
    const qreal base = override_ >= 0.f ? static_cast<qreal>(override_)
                                        : cfg.confThreshold();
    return static_cast<float>(qBound(0.05, base, 1.0));
}

float ModelRegistry::resolveNmsThreshold()
{
    // 审计 P3-20：nms 配 0 时 IoU(j,i) >= 0 对任意两框成立，同类别所有候选
    // 会被压成 1 框——密集场景等于成片漏报，这比"合并激进"严重，给下界；
    // 越界值（含负数）视为手改失误，回落出厂 0.45 而不是静默夹到边界。
    const qreal nms = ConfigManager::instance().nmsThreshold();
    if (nms >= 0.05 && nms <= 1.0) return static_cast<float>(nms);
    qWarning() << "[ModelRegistry] nms_threshold" << nms
               << "超出可用区间 [0.05, 1.0]，回落默认 0.45";
    return 0.45f;
}

// 路径反查不到库 id（未入库的临时模型）时，传空串给 resolveConfThreshold：
// modelConfThreshold("") 恒为负数 = "没有覆盖"，回落链自己就落到全局值上了，
// 所以这里不需要额外的"查不到"分支。
float ModelRegistry::resolveConfThresholdByPath(const QString &modelPath)
{
    return resolveConfThreshold(instance().findIdByModelFile(modelPath));
}
