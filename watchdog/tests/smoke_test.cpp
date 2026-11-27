// Dependency-free contract tests: JSON, hashes, RFC6455 frames, protocol,
// redaction, atomic writes and version manifest. No board libraries needed.
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>

#include "../common/hash.hpp"
#include "../common/json.hpp"
#include "../common/net.hpp"
#include "../common/proto.hpp"
#include "../common/util.hpp"
#include "../common/ws.hpp"

static int g_failures = 0;
static int g_checks = 0;
#define CHECK(condition, label)                                                \
    do {                                                                       \
        ++g_checks;                                                            \
        if (!(condition)) {                                                    \
            ++g_failures;                                                      \
            std::cerr << "FAIL [" << __LINE__ << "] " << label << std::endl;   \
        }                                                                      \
    } while (0)

static std::string tempRoot() {
#ifdef _WIN32
    const char* p = std::getenv("TEMP");
    return p ? std::string(p) : std::string(".");
#else
    return "/tmp";
#endif
}

int main() {
    using namespace wd;

    // ---- JSON ------------------------------------------------------------
    std::string error;
    const std::string source =
        "{\"a\":1,\"b\":[true,null,\"中文\\n\\\"x\"],\"c\":{\"d\":-2.5}}";
    const Json parsed = Json::parse(source, &error);
    CHECK(parsed.isObject(), "json object parsed");
    CHECK(error.empty(), "json parse has no error");
    CHECK(parsed.get("a").integer() == 1, "json integer");
    CHECK(parsed.get("b").size() == 3, "json array size");
    CHECK(parsed.get("b").at(0).boolean(), "json bool");
    CHECK(parsed.get("b").at(1).isNull(), "json null");
    CHECK(parsed.get("b").at(2).str() == "中文\n\"x", "json escapes + utf8");
    CHECK(parsed.get("c").get("d").num() == -2.5, "json nested number");
    const Json reparsed = Json::parse(parsed.dump(), &error);
    CHECK(reparsed.get("c").get("d").num() == -2.5, "json round trip");
    CHECK(Json::parse("{bad}", &error).isNull() && !error.empty(), "json error reported");

    const Json unicode = Json::parse("{\"s\":\"\\u4e2d\\u6587\"}", &error);
    CHECK(unicode.get("s").str() == "中文", "json \\u escape");

    // ---- hashes ----------------------------------------------------------
    CHECK(md5Hex("") == "d41d8cd98f00b204e9800998ecf8427e", "md5 empty vector");
    CHECK(md5Hex("abc") == "900150983cd24fb0d6963f7d28e17f72", "md5 abc vector");
    // RFC 6455 section 1.3: two documented key/accept pairs
    const std::string rfcKey = "x3JJHMbDL1EzLkh9GBhXDw==";
    CHECK(websocketAccept(rfcKey) == "HSmrc0sMlYUkAGmm5OPpG2HaGWk=",
          "RFC6455 Sec-WebSocket-Accept vector");
    CHECK(websocketAccept("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=",
          "RFC6455 handshake example vector");

    // ---- WebSocket frames ------------------------------------------------
    const std::string payload = "{\"msg_type\":\"device_status\",\"ts\":1761800000123}";
    const std::string masked = ws::encodeFrame(ws::Op::Text, payload, true, true, 0x11223344u);
    size_t used = 0;
    ws::Frame decoded;
    CHECK(ws::decodeFrame(masked, &used, &decoded), "masked frame decoded");
    CHECK(decoded.payload == payload, "masked payload round trip");
    CHECK(decoded.fin && decoded.opcode == ws::Op::Text, "frame fin/opcode");
    CHECK(used == masked.size(), "frame consumed exactly");
    CHECK(!ws::decodeFrame(masked.substr(0, 6), &used, &decoded), "partial frame rejected");

    const std::string unmasked = ws::encodeFrame(ws::Op::Text, payload, true, false, 0);
    CHECK(ws::decodeFrame(unmasked, &used, &decoded) && decoded.payload == payload,
          "server frame round trip");

    const std::string medium(300, 'x');
    const std::string mediumFrame = ws::encodeFrame(ws::Op::Binary, medium, true, true, 7u);
    CHECK(ws::decodeFrame(mediumFrame, &used, &decoded) && decoded.payload == medium,
          "16-bit length frame");
    const std::string large(70000, 'y');
    const std::string largeFrame = ws::encodeFrame(ws::Op::Binary, large, true, false, 0);
    CHECK(ws::decodeFrame(largeFrame, &used, &decoded) && decoded.payload == large,
          "64-bit length frame");

    const std::string handshake = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
                                  "Sec-WebSocket-Key: " + rfcKey + "\r\n\r\n";
    std::string value;
    CHECK(ws::headerValue(handshake, "sec-websocket-key", &value) && value == rfcKey,
          "case-insensitive header lookup");

    // ---- protocol envelope ----------------------------------------------
    Json data = Json::object();
    data.set("online", Json(true));
    const Json envelope = proto::envelope(proto::kDeviceStatus, "dev_rk3588_001",
                                          data, "abc123");
    CHECK(envelope.get("msg_type").str() == "device_status", "envelope msg_type");
    CHECK(envelope.get("dev_id").str() == "dev_rk3588_001", "envelope dev_id");
    CHECK(envelope.get("proto_ver").str() == "1.0", "envelope proto_ver");
    CHECK(envelope.get("msg_id").str() == "abc123", "envelope msg_id");
    CHECK(envelope.get("data").get("online").boolean(), "envelope data");
    CHECK(envelope.get("ts").integer() > 0, "envelope timestamp");
    CHECK(proto::validate(envelope, &error), "envelope validates");
    Json malformed = envelope.clone();
    malformed.erase("proto_ver");
    CHECK(!proto::validate(malformed, &error), "missing common field rejected");

    // ---- redaction + patch merge ----------------------------------------
    const Json config = Json::parse(
        "{\"gb28181\":{\"platform\":{\"password\":\"12345678\"}},"
        "\"video\":{\"renderMode\":\"auto\"}}", &error);
    const Json redacted = redact(config);
    CHECK(redacted.get("gb28181").get("platform").get("password").str() == "***",
          "password redacted");
    CHECK(config.get("gb28181").get("platform").get("password").str() == "12345678",
          "redaction does not mutate source");
    const Json patch = Json::parse(
        "{\"gb28181\":{\"platform\":{\"password\":\"***\"}},"
        "\"video\":{\"renderMode\":\"cpu\"}}", &error);
    const Json merged = mergeJson(config.clone(), patch);
    CHECK(merged.get("gb28181").get("platform").get("password").str() == "12345678",
          "redaction placeholder skipped on merge");
    CHECK(merged.get("video").get("renderMode").str() == "cpu", "patch applied");

    // ---- URL + paths -----------------------------------------------------
    Url url;
    CHECK(parseUrl("ws://192.168.2.100:9000/ws", &url, &error), "ws url parsed");
    CHECK(url.scheme == "ws" && url.host == "192.168.2.100" && url.port == 9000 &&
          url.path == "/ws", "ws url fields");
    CHECK(parseUrl("https://example.com/f.bin", &url, &error) && url.port == 443,
          "https default port");
    CHECK(isUnder("/opt/idge/model/a.rknn", "/opt/idge"), "path containment");
    CHECK(!isUnder("/opt/idge2/model/a.rknn", "/opt/idge"), "prefix boundary");
    CHECK(normalizePath("/opt/idge/model/../model/a.rknn") == "/opt/idge/model/a.rknn",
          "path normalisation");

    // ---- atomic writes, backup, restore, md5 -----------------------------
    const std::string dir = joinPath(tempRoot(),
        "idge_watchdog_test_" + std::to_string(proto::nowMs()));
    CHECK(ensureDir(dir, &error), "temporary directory created");
    const std::string target = joinPath(dir, "idge.json");
    CHECK(atomicWrite(target, "{\"v\":1}", &error), "atomic write");
    std::string text;
    CHECK(readFile(target, &text, &error) && text == "{\"v\":1}", "atomic write content");
    std::string backup;
    CHECK(backupFile(target, joinPath(dir, "backup"), 0, &backup, &error), "backup created");
    CHECK(fileExists(backup), "backup file exists");
    CHECK(atomicWrite(target, "{\"v\":2}", &error), "second atomic write");
    CHECK(atomicReplace(backup, target, &error), "backup restored");
    CHECK(readFile(target, &text, &error) && text == "{\"v\":1}", "restore content");
    std::string digest;
    CHECK(md5File(target, &digest, &error) && digest == md5Hex("{\"v\":1}"),
          "md5 of file matches md5 of bytes");

    // ---- version manifest ------------------------------------------------
    VersionStore versions;
    CHECK(versions.load(joinPath(dir, "version.json"), &error), "version store created");
    versions.setSysVersion("v9.9.9");
    versions.setConfigVersion("c7");
    versions.setModel("home-yolo", "v2.2", "deadbeef");
    CHECK(versions.sysVersion() == "v9.9.9", "version store sys_version");
    CHECK(versions.configVersion() == "c7", "version store config_version");
    CHECK(versions.models().size() == 1, "version store models");
    VersionStore reloaded;
    CHECK(reloaded.load(joinPath(dir, "version.json"), &error) &&
          reloaded.sysVersion() == "v9.9.9", "version store persisted");

    std::remove(joinPath(dir, "version.json").c_str());
    std::remove(backup.c_str());
    std::remove(target.c_str());

    std::cout << (g_failures == 0 ? "PASS " : "FAIL ")
              << g_checks - g_failures << "/" << g_checks << " checks" << std::endl;
    return g_failures == 0 ? 0 : 1;
}
