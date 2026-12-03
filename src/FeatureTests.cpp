#include "AccountLibrary.h"
#include "AppUpdate.h"
#include "BrowserSignIn.h"
#include "CodexUsageFetcher.h"
#include "GrokBilling.h"
#include "GlassRenderer.h"
#include "ProxyConfig.h"
#include "QuotaEstimate.h"
#include "ResetStatus.h"
#include "SessionIndex.h"
#include "TextUtil.h"

#include <Windows.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

int gFailures = 0;

void Expect(bool condition, const char* name) {
    if (!condition) {
        std::cerr << "FAIL " << name << "\n";
        ++gFailures;
    } else {
        std::cout << "ok " << name << "\n";
    }
}

std::wstring MakeTempRoot() {
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring root = std::wstring(temp) + L"codex-usage-tests-" + std::to_wstring(GetCurrentProcessId());
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    return root;
}

void WriteBytes(const std::wstring& path, const std::string& content) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << content;
}

std::string ReadBytes(const std::wstring& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

void TestAccounts() {
    const std::wstring root = MakeTempRoot();
    const std::wstring official = root + L"\\official\\auth.json";
    WriteBytes(official, "{\"access_token\":\"official-token\",\"account_id\":\"keep\"}");
    const auto before = std::filesystem::last_write_time(official);
    AccountLibrary library(root);
    const AccountOpResult missing = library.ImportText("{\"refresh_token\":\"x\"}", L"codex");
    Expect(!missing.success, "reject json without access_token");
    Expect(!std::filesystem::exists(library.AccountsDirectory() + L"\\account.json"), "no file after reject");

    const AccountOpResult imported = library.ImportText(
        "{\"type\":\"codex\",\"access_token\":\"test-access-token\",\"account_id\":\"acct-1\",\"id_token\":\"not-a-jwt\"}",
        L"codex");
    Expect(imported.success, "import text");
    const AccountOpResult again = library.ImportText(
        "{\"type\":\"codex\",\"access_token\":\"test-access-token-2\",\"account_id\":\"acct-1\"}",
        L"codex");
    Expect(again.success && again.id == imported.id, "same account_id overwrites one copy");
    Expect(library.List(L"codex").size() == 1, "one codex account");
    Expect(library.SetAlias(imported.id, L"work").success, "alias");
    Expect(library.List(L"codex").front().label == L"work", "alias is the label");
    const std::string index = ReadBytes(library.IndexPath());
    Expect(index.find("access_token") == std::string::npos, "index has no token");
    Expect(std::filesystem::last_write_time(official) == before, "official auth.json was not touched");
    Expect(library.Delete(imported.id).success, "delete copy");
    Expect(library.List(L"").empty(), "deleted account is gone");
    const AccountOpResult xai = library.ImportText(
        "{\"type\":\"xai\",\"access_token\":\"grok-token\",\"sub\":\"grok-1\",\"email\":\"grok@example.test\"}",
        L"codex");
    Expect(xai.success, "xai json imports even when the caller says codex");
    const std::vector<AccountEntry> grokAccounts = library.List(L"grok");
    Expect(grokAccounts.size() == 1 && grokAccounts.front().label == L"grok@example.test", "xai json is a grok account");
    Expect(library.List(L"codex").empty(), "xai json is not listed as codex");
    const std::string issPayload = R"({"iss":"https://auth.x.ai"})";
    std::string payload = issPayload;
    const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string encoded;
    for (size_t i = 0; i < payload.size(); i += 3) {
        const unsigned int n = (static_cast<unsigned char>(payload[i]) << 16)
            | ((i + 1 < payload.size() ? static_cast<unsigned char>(payload[i + 1]) : 0) << 8)
            | (i + 2 < payload.size() ? static_cast<unsigned char>(payload[i + 2]) : 0);
        encoded.push_back(table[(n >> 18) & 63]);
        encoded.push_back(table[(n >> 12) & 63]);
        if (i + 1 < payload.size()) {
            encoded.push_back(table[(n >> 6) & 63]);
        }
        if (i + 2 < payload.size()) {
            encoded.push_back(table[n & 63]);
        }
    }
    const AccountOpResult browser = library.ImportText(
        std::string("{\"access_token\":\"aaa.") + encoded + ".sig\",\"refresh_token\":\"r\",\"sub\":\"browser-grok\"}",
        L"codex");
    Expect(browser.success, "browser grok token without type imports");
    bool browserIsGrok = false;
    for (const AccountEntry& entry : library.List(L"grok")) {
        if (entry.id == browser.id) {
            browserIsGrok = true;
        }
    }
    Expect(browserIsGrok, "token issued by auth.x.ai is grok");
    std::filesystem::remove_all(root);
}

void TestResetStatus() {
    const ResetStatusInfo info = ParseResetStatusJson(
        "{\"events\":[{\"kind\":\"reset_completed\",\"resetType\":\"global\",\"announcedAt\":\"2026-09-12T08:09:17Z\",\"text\":\"Reset all propagated\",\"source\":{\"url\":\"https://example.test/reset\"}}]}");
    Expect(info.success, "parse reset status");
    Expect(info.summary == L"Reset all propagated", "reset summary");
    Expect(info.url == L"https://example.test/reset", "reset url");
}

void TestEstimate() {
    const std::wstring root = MakeTempRoot();
    const std::wstring history = root + L"\\quota-estimate-history.json";
    const QuotaEstimateView first = RecordWeeklyEstimate(history, 40, false, 0, true);
    const QuotaEstimateView second = RecordWeeklyEstimate(history, 55, false, 0, true);
    Expect(first.wroteHistory && second.wroteHistory, "estimate writes history");
    const std::string text = ReadBytes(history);
    Expect(text.find("\"week\"") != std::string::npos, "history has a week");
    const size_t firstWeek = text.find("\"week\"");
    Expect(firstWeek != std::string::npos && text.find("\"week\"", firstWeek + 6) == std::string::npos, "same week is one row");
    const auto stamp = std::filesystem::last_write_time(history);
    RecordWeeklyEstimate(history, 10, true, 12, false);
    Expect(std::filesystem::last_write_time(history) == stamp, "disabled estimate does not write");
    Expect(text.find("access_token") == std::string::npos, "estimate history has no token");
    std::filesystem::remove_all(root);
}

void TestSessions() {
    const std::wstring root = MakeTempRoot();
    const std::wstring logs = root + L"\\logs";
    const std::wstring index = root + L"\\index";
    SYSTEMTIME now = {};
    GetLocalTime(&now);
    const std::string day = std::to_string(now.wYear) + (now.wMonth < 10 ? "-0" : "-")
        + std::to_string(now.wMonth) + "-01";
    WriteBytes(logs + L"\\a.jsonl",
        "{\"timestamp\":\"" + day + "T01:00:00Z\",\"payload\":{\"model\":\"priced-test\",\"info\":{\"total_token_usage\":{\"input_tokens\":1000,\"cached_input_tokens\":0,\"output_tokens\":10}}}}\n");
    WriteBytes(logs + L"\\b.jsonl",
        "{\"timestamp\":\"" + day + "T02:00:00Z\",\"payload\":{\"model\":\"mystery-model\",\"info\":{\"total_token_usage\":{\"input_tokens\":5,\"cached_input_tokens\":0,\"output_tokens\":5}}}}\n");
    SessionIndex sessions(logs, index);
    sessions.SetPriceForTest(L"priced-test", 2.0, 1.0, 8.0);
    const SessionScan first = sessions.Scan(UsageRange::Month);
    Expect(first.success && first.filesRead == 2, "first scan reads both files");
    const SessionScan second = sessions.Scan(UsageRange::Month);
    if (!(second.filesRead == 0 && second.filesSkipped == 2)) {
        std::cout << "read=" << second.filesRead << " skip=" << second.filesSkipped << "\n";
        std::cout << ReadBytes(index + L"\\sessions.json").substr(0, 240) << "\n";
    }
    Expect(second.filesRead == 0 && second.filesSkipped == 2, "second scan skips unchanged files");
    bool unknown = false;
    bool priced = false;
    for (const SessionRow& row : second.recent) {
        if (row.model == L"mystery-model") {
            unknown = !row.hasCost && row.status == L"unknown-model";
        }
        if (row.model == L"priced-test") {
            priced = row.hasCost && row.costUsd > 0;
        }
    }
    Expect(unknown, "unknown model has no invented cost");
    Expect(priced, "priced model has a cost");
    const std::wstring sessionIndex = logs + L"\\session_index.jsonl";
    WriteBytes(sessionIndex, "{\"path\":\"old\"}\n");
    const int before = static_cast<int>(std::distance(std::filesystem::directory_iterator(logs), std::filesystem::directory_iterator()));
    std::wstring error;
    Expect(sessions.RepairSessionIndex(sessionIndex, &error), "repair session index");
    Expect(std::filesystem::exists(sessionIndex + L".bak-" + std::to_wstring(0)) || !std::filesystem::directory_iterator(logs)->path().empty(), "backup search is possible");
    bool backup = false;
    for (const auto& entry : std::filesystem::directory_iterator(logs)) {
        if (entry.path().filename().wstring().find(L"session_index.jsonl.bak-") != std::wstring::npos) {
            backup = true;
        }
    }
    Expect(backup, "repair writes a backup");
    const int after = static_cast<int>(std::distance(std::filesystem::recursive_directory_iterator(logs), std::filesystem::recursive_directory_iterator()));
    Expect(after >= before, "repair does not delete session files");
    std::filesystem::remove_all(root);
}

void TestUsageWindows() {
    CodexUsageFetcher fetcher;
    std::wstring error;
    const UsageSnapshot weeklyOnly = fetcher.ParseUsageJson(
        "{\"email\":\"branch@example.test\",\"plan_type\":\"pro\",\"rate_limit\":{\"primary_window\":{\"used_percent\":100,\"limit_window_seconds\":604800,\"reset_after_seconds\":183554,\"reset_at\":1790569802}}}",
        &error);
    Expect(weeklyOnly.success && weeklyOnly.weekly.available && !weeklyOnly.fiveHour.available, "weekly-only primary window");
    Expect(weeklyOnly.weekly.usedPercent == 100 && weeklyOnly.weekly.remainingPercent == 0, "exhausted weekly remaining is 0");
    Expect(weeklyOnly.weekly.windowSeconds == 604800, "weekly window is 7 days");

    const UsageSnapshot both = fetcher.ParseUsageJson(
        "{\"rate_limit\":{\"primary_window\":{\"used_percent\":10,\"limit_window_seconds\":18000,\"reset_after_seconds\":1000,\"reset_at\":1700000000},\"secondary_window\":{\"used_percent\":40,\"limit_window_seconds\":604800,\"reset_after_seconds\":2000,\"reset_at\":1700500000}}}",
        &error);
    Expect(both.success && both.fiveHour.available && both.weekly.available, "short primary is 5h");
    Expect(both.fiveHour.remainingPercent == 90 && both.weekly.remainingPercent == 60, "remaining is 100 minus used");

    const UsageSnapshot missing = fetcher.ParseUsageJson("{\"email\":\"x\"}", &error);
    Expect(!missing.success, "usage without rate_limit windows fails");
}

void TestGrok() {
    const GrokSnapshot snapshot = ParseGrokBillingJson(
        "{\"config\":{\"creditUsagePercent\":8,\"currentPeriod\":{\"type\":\"USAGE_PERIOD_TYPE_WEEKLY\"},\"productUsage\":[{\"product\":\"GrokBuild\",\"usagePercent\":8},{\"product\":\"GrokChat\",\"usagePercent\":1},{\"product\":\"GrokImagine\",\"usagePercent\":null}],\"prepaidBalance\":{\"val\":12},\"onDemandUsed\":{\"val\":3}}}");
    Expect(snapshot.success, "parse grok billing");
    Expect(snapshot.products.size() == 3, "three grok products");
    Expect(snapshot.products[0].name == L"Build" && snapshot.products[1].name == L"Chat" && snapshot.products[2].name == L"Imagine", "product names");
    Expect(!snapshot.products[2].hasPercent, "null usage is not invented");
    const GrokSnapshot zero = ParseGrokBillingJson(
        "{\"config\":{\"currentPeriod\":{\"type\":\"USAGE_PERIOD_TYPE_WEEKLY\",\"end\":\"2026-10-01T00:00:00Z\"},\"isUnifiedBillingUser\":true,\"prepaidBalance\":{\"val\":0}}}");
    Expect(zero.success && zero.hasUsagePercent && zero.usagePercent == 0, "omitted grok usage is zero");
    Expect(GrokWeeklyRemainingPercent(snapshot) == 92, "grok weekly remaining is 100 minus used");
    Expect(GrokWeeklyRemainingPercent(zero) == 100, "zero grok usage remains full");
    Expect(GrokWeeklyRemainingPercent(GrokSnapshot{}) == -1, "missing grok usage has no remaining");
    Expect(GrokTokenNeedsRefresh("eyJhbGciOiJub25lIn0.eyJleHAiOjEwfQ.x", 100, 300), "expired grok access token needs refresh");
    Expect(!GrokTokenNeedsRefresh("eyJhbGciOiJub25lIn0.eyJleHAiOjIwMDAwMDAwMDB9.x", 100, 300), "fresh grok access token does not refresh yet");
    Expect(GrokTokenNeedsRefresh("", 100, 300), "missing grok access token needs refresh");
    Expect(GrokTokenNeedsRefresh("eyJhbGciOiJub25lIn0.eyJleHAiOjIwMDAwMDAwMDB9.x", 2000000000 - 3599, kGrokRefreshLeadSeconds), "grok token inside the one-hour lead is due");
    Expect(!GrokTokenNeedsRefresh("eyJhbGciOiJub25lIn0.eyJleHAiOjIwMDAwMDAwMDB9.x", 2000000000 - 7200, kGrokRefreshLeadSeconds), "grok token outside the one-hour lead waits");
}

void TestProxyAndUpdate() {
    Expect(BuildSocksGreeting(false) == std::string("\x05\x01\x00", 3), "socks greeting");
    Expect(BuildSocksGreeting(true).size() == 4, "socks auth greeting");
    const std::string ini = "[features]\nproxy_mode=1\nproxy_server=127.0.0.1:1\nproxy_user=u\n";
    Expect(!ProxyIniContainsSecret(ini), "settings text has no password");
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring file = std::wstring(temp) + L"codex-usage-hash.txt";
    WriteBytes(file, "abc");
    std::wstring hex;
    Expect(Sha256OfFile(file, &hex), "hash file");
    Expect(DigestMatches(L"sha256:" + hex, hex), "digest match");
    Expect(!DigestMatches(L"sha256:00", hex), "digest mismatch");
    std::filesystem::remove(file);
}

void TestGeminiModelIq() {
    const std::string path = "/assets/model-iq-metrics-abc123.json";
    Expect(ExtractGeminiMetricsPathFromJs("const METRICS_URL = '" + path + "';") == path,
        "gemini metrics path single quotes");
    Expect(ExtractGeminiMetricsPathFromJs("let METRICS_URL\t=\n\"" + path + "\";") == path,
        "gemini metrics path double quotes and whitespace");
    for (const std::string invalid : std::vector<std::string>{"relative.json", "//evil.test/a.json", "/a.json?x=1",
        "/a.JSON", "/a b.json", "/a\tb.json", "/a\nb.json", "", "https://evil.test/a.json"}) {
        Expect(!ExtractGeminiMetricsPathFromJs("METRICS_URL='" + invalid + "';"),
            "gemini metrics rejects unsafe path");
    }
    for (char control : {'\0', '\x01', '\x7f'}) {
        Expect(!ExtractGeminiMetricsPathFromJs("METRICS_URL='/a" + std::string(1, control) + ".json';"),
            "gemini metrics rejects control character");
    }
    Expect(!ExtractGeminiMetricsPathFromJs("OTHER_METRICS_URL='/a.json';"),
        "gemini metrics requires exact variable");
    Expect(!ExtractGeminiMetricsPathFromJs("METRICS_URL='/a.json\";"),
        "gemini metrics rejects mismatched quotes");
    Expect(!ExtractGeminiMetricsPathFromJs("const nothing = 1;"), "gemini metrics missing assignment");
    Expect(Sha256HexUtf8("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
        "sha256 empty input");
    Expect(Sha256HexUtf8("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
        "sha256 abc lowercase hex");
    Expect(Sha256HexUtf8(std::string("a\0b", 3))
        == "59b271ae1bbcb1d31d41929817f4b16fb439eb4f31520b5ad1d5ce98920a7138",
        "sha256 includes embedded nul");
    Expect(Sha256HexUtf8("\xe4\xbd\xa0\xe5\xa5\xbd")
        == "670d9743542cae3ea7ebe36af56bd53648b0a1126162e78d81a32934a711302e",
        "sha256 utf8 bytes");

    const std::string scores = R"({
        "schema":1,
        "round":{"id":"round-1","score_max":150,"published_at":"published",
            "completed_at":"completed","verified_at":"verified"},
        "tasks":[{"id":"combined","weight":60},{"id":"pompeii","weight":45},
            {"id":"pelican","weight":22.5},{"id":"candy","weight":22.5}],
        "models":[
            {"id":"gemini-4-argon","name":"Gemini 4 Argon","variants":[
                {"id":"argon-high","effort":"high","score":100},
                {"id":"argon-low","effort":"low","score":85},
                {"id":"argon-zero","effort":"zero","score":0},
                {"id":"duplicate","effort":"high","score":149},
                {"id":"null","effort":"null","score":null},
                {"id":"missing","effort":"missing"},
                {"id":"","effort":"high","score":150},
                {"id":"empty-effort","effort":"","score":150},
                {"id":"negative","effort":"negative","score":-1},
                {"id":"large","effort":"large","score":151},
                {"id":"text","effort":"text","score":"120"}]},
            {"id":"gemini-3.8-flash","name":"","variants":[
                {"id":"flash-high","effort":"high","score":100},
                {"id":"flash-max","effort":"max","score":150}]},
            {"id":"","variants":[{"id":"bad","effort":"high","score":150}]},
            {"id":"missing-variants"}]
    })";
    const std::string metrics = R"({"schema":"gemini-iq-metrics/1","round_id":"round-1",
        "items":[
            {"variant_id":"argon-high","task_id":"combined","duration_seconds":60,"api_equivalent_usd":1},
            {"variant_id":"argon-high","task_id":"pompeii","duration_seconds":120,"api_equivalent_usd":2},
            {"variant_id":"argon-high","task_id":"pelican","duration_seconds":180,"api_equivalent_usd":3},
            {"variant_id":"argon-high","task_id":"candy","duration_seconds":240,"api_equivalent_usd":4},
            {"variant_id":"argon-high","task_id":"candy","duration_seconds":999,"api_equivalent_usd":999},
            {"variant_id":"argon-high","task_id":"other","duration_seconds":999,"api_equivalent_usd":999},
            {"variant_id":"unknown","task_id":"candy","duration_seconds":999,"api_equivalent_usd":999}]
    })";
    const auto replace = [](std::string text, const std::string& from, const std::string& to) {
        text.replace(text.find(from), from.size(), to);
        return text;
    };
    CodexUsageFetcher fetcher;
    std::wstring error = L"stale";
    const auto parsed = fetcher.ParseGeminiModelIqJson(scores, metrics, &error);
    Expect(parsed.success && error.empty() && parsed.errorMessage.empty() && parsed.scores.size() == 5,
        "gemini parses all models and skips invalid variants");
    Expect(parsed.updatedAt == L"published" && parsed.benchmarkId == L"round-1",
        "gemini round metadata");
    if (parsed.scores.size() == 5) {
        Expect(parsed.scores[0].score == 150 && parsed.scores[2].label == L"Gemini-3.8 Flash high"
            && parsed.scores[1].label == L"Gemini 4 Argon high",
            "gemini sorts score descending then label ascending");
        const auto& high = parsed.scores[1];
        Expect(high.model == L"gemini-4-argon" && high.effort == L"high"
            && high.familyKey == L"gemini" && high.familyLabel == L"Gemini"
            && high.updatedAt == L"published" && !high.updatedAtDay,
            "gemini identity family and timestamp");
        Expect(high.score == 100 && high.status == L"green" && parsed.scores[3].status == L"yellow"
            && parsed.scores[4].status == L"red", "gemini thresholds and deduplication");
        Expect(high.hasDuration && high.averageMinutes == 10 && high.hasPrice && high.averagePriceUsd == 10,
            "gemini sums four distinct tasks without averaging or duplicates");
        Expect(!parsed.scores[0].hasDuration && !parsed.scores[0].hasPrice,
            "gemini metrics stay attached to variant id");
    }
    const auto noMetrics = fetcher.ParseGeminiModelIqJson(scores, std::nullopt, nullptr);
    Expect(noMetrics.success && !noMetrics.scores[1].hasDuration && !noMetrics.scores[1].hasPrice,
        "gemini scores work without metrics");
    auto changed = replace(scores, "\"published_at\":\"published\",", "");
    Expect(fetcher.ParseGeminiModelIqJson(changed, std::nullopt, nullptr).updatedAt == L"completed",
        "gemini completed timestamp fallback");
    changed = replace(changed, "\"completed_at\":\"completed\",", "");
    Expect(fetcher.ParseGeminiModelIqJson(changed, std::nullopt, nullptr).updatedAt == L"verified",
        "gemini verified timestamp fallback");
    for (const std::string invalid : std::vector<std::string>{" \t\r\n<html>", "{", "[]", "{}",
        replace(scores, "\"schema\":1", "\"schema\":2"),
        replace(scores, "\"schema\":1", "\"schema\":\"1\""),
        replace(scores, "\"score_max\":150", "\"score_max\":149"),
        replace(scores, "\"round\":{", "\"round\":null,\"unused\":{"),
        replace(scores, "\"weight\":60", "\"weight\":59"),
        replace(scores, "\"weight\":60", "\"weight\":-60"),
        replace(scores, "\"weight\":60", "\"weight\":1e999"),
        replace(scores, "\"weight\":60", "\"weight\":\"60\""),
        replace(scores, "\"id\":\"candy\"", "\"id\":\"pelican\""),
        replace(scores, "\"tasks\":[", "\"tasks\":null,\"unused\":["),
        replace(scores, "\"models\":[", "\"models\":null,\"unused\":["),
        replace(scores, "\"models\":[", "\"models\":[],\"unused\":[")}) {
        error.clear();
        const auto rejected = fetcher.ParseGeminiModelIqJson(invalid, std::nullopt, &error);
        Expect(!rejected.success && !error.empty() && error == rejected.errorMessage,
            "gemini rejects invalid score contract with error");
    }
    Expect(fetcher.ParseGeminiModelIqJson(replace(scores, "\"weight\":60", "\"weight\":60.0000000005"),
        std::nullopt, nullptr).success, "gemini accepts weight sum within tolerance");
    Expect(!fetcher.ParseGeminiModelIqJson(replace(scores, "\"weight\":60", "\"weight\":60.000000002"),
        std::nullopt, nullptr).success, "gemini rejects weight sum outside tolerance");
    for (const std::string invalid : std::vector<std::string>{" \n<html>", "{", "[]", "{}",
        replace(metrics, "gemini-iq-metrics/1", "gemini-iq-metrics/2"),
        replace(metrics, "round-1", "round-2"),
        replace(metrics, "\"items\":[", "\"items\":null,\"unused\":["),
        replace(metrics, "\"schema\":", "\"score_source_sha256\":\"bad\",\"schema\":"),
        replace(metrics, "\"schema\":", "\"score_source_sha256\":42,\"schema\":"),
        replace(metrics, "\"task_id\":\"combined\"", "\"task_id\":\"unknown\"")}) {
        const auto degraded = fetcher.ParseGeminiModelIqJson(scores, invalid, &error);
        Expect(degraded.success && error.empty() && !degraded.scores[1].hasDuration
            && !degraded.scores[1].hasPrice, "gemini invalid metrics preserve scores");
    }
    for (const std::string value : {"-1", "null", "\"60\"", "1e999"}) {
        const auto degraded = fetcher.ParseGeminiModelIqJson(scores,
            replace(metrics, "\"duration_seconds\":60", "\"duration_seconds\":" + value), nullptr);
        Expect(degraded.success && !degraded.scores[1].hasDuration,
            "gemini invalid duration disables duration");
        const auto badPrice = fetcher.ParseGeminiModelIqJson(scores,
            replace(metrics, "\"api_equivalent_usd\":1", "\"api_equivalent_usd\":" + value), nullptr);
        Expect(badPrice.success && !badPrice.scores[1].hasPrice, "gemini invalid price disables price");
    }
    const auto durationOnly = fetcher.ParseGeminiModelIqJson(scores,
        replace(metrics, "\"api_equivalent_usd\":1", "\"other\":1"), nullptr);
    Expect(durationOnly.scores[1].hasDuration && !durationOnly.scores[1].hasPrice,
        "gemini missing price preserves duration");
    const auto priceOnly = fetcher.ParseGeminiModelIqJson(scores,
        replace(metrics, "\"duration_seconds\":60", "\"other\":60"), nullptr);
    Expect(!priceOnly.scores[1].hasDuration && priceOnly.scores[1].hasPrice,
        "gemini missing duration preserves price");
    const auto zero = fetcher.ParseGeminiModelIqJson(scores,
        replace(replace(metrics, "\"duration_seconds\":60", "\"duration_seconds\":0"),
            "\"api_equivalent_usd\":1", "\"api_equivalent_usd\":0"), nullptr);
    Expect(zero.scores[1].hasDuration && zero.scores[1].averageMinutes == 9
        && zero.scores[1].hasPrice && zero.scores[1].averagePriceUsd == 9,
        "gemini zero metrics are valid");
    std::string hash = Sha256HexUtf8(scores);
    for (char& ch : hash) if (ch >= 'a' && ch <= 'f') ch = static_cast<char>(ch - 'a' + 'A');
    for (const auto& digest : {hash, std::string()}) {
        const auto verified = fetcher.ParseGeminiModelIqJson(scores,
            replace(metrics, "\"schema\":", "\"score_source_sha256\":\"" + digest + "\",\"schema\":"), nullptr);
        Expect(verified.success && verified.scores[1].hasDuration && verified.scores[1].hasPrice,
            "gemini accepts uppercase or empty source hash");
    }
    const auto overflow = fetcher.ParseGeminiModelIqJson(scores,
        replace(replace(metrics, "\"duration_seconds\":60", "\"duration_seconds\":1.7e308"),
            "\"duration_seconds\":120", "\"duration_seconds\":1.7e308"), nullptr);
    Expect(overflow.success && !overflow.scores[1].hasDuration && overflow.scores[1].hasPrice,
        "gemini duration overflow preserves independent price");

    ModelIqSnapshot gpt;
    gpt.success = true;
    ModelIqScore gptScore;
    gptScore.model = L"gpt-6-sol";
    gptScore.effort = L"high";
    gptScore.label = L"GPT-6 Sol high";
    gptScore.score = 100;
    gpt.scores = {gptScore, parsed.scores[1]};
    const auto merged = MergeModelIqSnapshots(gpt, parsed, RadarMetricKind::VisualSpatial);
    Expect(merged.success && merged.kind == RadarMetricKind::VisualSpatial && merged.scores.size() == 6,
        "merge combines and deduplicates both sources");
    Expect(merged.scores[0].score == 150 && merged.scores[1].label == L"GPT-6 Sol high",
        "merge sorts scores and tied labels");
    ModelIqSnapshot failed;
    failed.errorMessage = L"GPT failed";
    failed.scores = {gptScore};
    Expect(MergeModelIqSnapshots(failed, parsed, RadarMetricKind::SoftwareEngineering).scores.size() == 5,
        "merge ignores failed source scores");
    Expect(MergeModelIqSnapshots(gpt, failed, RadarMetricKind::SoftwareEngineering).success,
        "merge retains GPT when Gemini fails");
    Expect(MergeModelIqSnapshots(failed, parsed, RadarMetricKind::SoftwareEngineering).errorMessage.empty(),
        "merge success clears source errors");
    ModelIqSnapshot otherFailed;
    otherFailed.errorMessage = L"Gemini failed";
    const auto bothFailed = MergeModelIqSnapshots(failed, otherFailed, RadarMetricKind::VisualSpatial);
    Expect(!bothFailed.success && bothFailed.errorMessage == L"GPT failed; Gemini failed"
        && bothFailed.kind == RadarMetricKind::VisualSpatial, "merge concatenates errors cleanly");
    Expect(MergeModelIqSnapshots({}, failed, RadarMetricKind::SoftwareEngineering).errorMessage == L"GPT failed",
        "merge omits empty errors");
    ModelIqSnapshot emptySuccess;
    emptySuccess.success = true;
    Expect(!MergeModelIqSnapshots(emptySuccess, {}, RadarMetricKind::SoftwareEngineering).success,
        "merge rejects empty successful sources");
    Expect(ModelNameMatchesQuery(L"gemini-4-argon", L"Gemini 4 Argon high", L"high", L"ARGON"),
        "gemini name query ignores case");
    Expect(ModelNameMatchesQuery(L"gemini-3.8-flash", L"Gemini 3.8 Flash high", L"high", L"luna flash"),
        "gemini name query OR terms");
    Expect(!ModelNameMatchesQuery(L"gemini-4-argon", L"Gemini 4 Argon high", L"high", L"high"),
        "gemini name query excludes effort");
}

void TestModelNameQuery() {
    Expect(ModelNameMatchesQuery(L"gpt-6-sol", L"GPT-6 Sol ultra", L"ultra", L""), "empty query keeps every model");
    Expect(ModelNameMatchesQuery(L"gpt-6-sol", L"GPT-6 Sol ultra", L"ultra", L"   "), "blank query keeps every model");
    Expect(ModelNameMatchesQuery(L"gpt-6-luna", L"GPT-6 Luna xhigh", L"xhigh", L"luna"), "luna matches luna id");
    Expect(ModelNameMatchesQuery(L"gpt-5.6-luna", L"GPT-5.6 Luna max", L"max", L"Luna"), "luna match ignores case");
    Expect(!ModelNameMatchesQuery(L"gpt-6-sol", L"GPT-6 Sol ultra", L"ultra", L"luna"), "luna skips sol");
    Expect(ModelNameMatchesQuery(L"deepseek-v4-flash", L"Deepseek V4 Flash high", L"high", L"flash"), "flash matches deepseek");
    Expect(ModelNameMatchesQuery(L"glm-5.3-flash", L"GLM-5.3 Flash max", L"max", L"flash"), "flash matches glm");
    Expect(ModelNameMatchesQuery(L"gpt-6-luna", L"GPT-6 Luna xhigh", L"xhigh", L"flash luna"), "space means or, luna side");
    Expect(ModelNameMatchesQuery(L"glm-5.3-flash", L"GLM-5.3 Flash max", L"max", L"flash luna"), "space means or, flash side");
    Expect(!ModelNameMatchesQuery(L"gpt-6-sol", L"GPT-6 Sol ultra", L"ultra", L"flash luna"), "space or still excludes sol");
    Expect(!ModelNameMatchesQuery(L"gpt-6-sol", L"GPT-6 Sol ultra", L"ultra", L"ultra"), "effort word is not the model name");
    SYSTEMTIME utcGrade = {2026, 9, 0, 29, 7, 28, 15, 0};
    SYSTEMTIME localGrade = {};
    Expect(SystemTimeToTzSpecificLocalTime(nullptr, &utcGrade, &localGrade) != 0, "convert grade time to system timezone");
    wchar_t localGradeText[32] = {};
    swprintf_s(localGradeText, L"%02u-%02u %02u:%02u", localGrade.wMonth, localGrade.wDay, localGrade.wHour, localGrade.wMinute);
    Expect(FormatScoreUpdatedAt(L"2026-09-29T15:28:15+08:00", false) == localGradeText, "precise grade time uses local timezone");
    Expect(FormatScoreUpdatedAt(L"2026-09-29T07:28:15Z", false) == localGradeText, "UTC grade time uses local timezone");
    Expect(FormatScoreUpdatedAt(L"2026-09-29T07:28:15.123Z", false) == localGradeText, "fractional seconds preserve local grade time");
    Expect(FormatScoreUpdatedAt(L"2026-09-29T07:28:15-00:00", false) == localGradeText, "negative zero offset preserves grade time");
    Expect(FormatScoreUpdatedAt(L"2026-09-28T23:28:15-08:00", false) == localGradeText, "offset conversion crosses date boundary");
    Expect(FormatScoreUpdatedAt(L"2026-10-18T00:00:00Z", true) == L"10-18", "day bucket hides midnight");
    Expect(FormatScoreUpdatedAt(L"", false) == L"--", "missing update time");
    Expect(FormatScoreUpdatedAt(L"bad", false) == L"--", "bad update time");
    Expect(FormatRadarCostText(true, 1.25) == L"$1.25", "cost keeps the dollar against the amount");
    Expect(FormatRadarCostText(true, 10.5) == L"$10.50", "two-digit cost has no gap after the dollar");
    Expect(FormatRadarCostText(true, 0.11) == L"$0.11", "sub-dollar cost has no gap after the dollar");
    Expect(FormatRadarCostText(false, 3.0) == L"--", "missing cost stays a dash");
    Expect(FormatRadarCostText(true, 18.57).find(L"$ ") == std::wstring::npos, "formatted cost contains no space after the dollar");
    Expect(ModelScoreDisplayName(L"GPT-6.1 Sol ultra", L"ultra") == L"GPT-6.1 Sol", "display name drops the effort word");
    Expect(ModelScoreDisplayName(L"GPT-5.6 Luna", L"") == L"GPT-5.6 Luna", "display name without effort stays whole");
    Expect(RadarScoreTableMinimumClientWidth(90, 72, 52, 64, 68, 92, 3, 6, 4, 14) == 90 + 3 + 6 + 4 + 72 + 52 + 64 + 68 + 92 + 2 + 28,
        "score table width reserves the full model name");
    bool uniqueDark = true;
    bool uniqueLight = true;
    for (int i = 0; i < 40 && (uniqueDark || uniqueLight); ++i) {
        for (int j = i + 1; j < 40; ++j) {
            if (SeriesModelColor(i, false) == SeriesModelColor(j, false)) {
                uniqueDark = false;
            }
            if (SeriesModelColor(i, true) == SeriesModelColor(j, true)) {
                uniqueLight = false;
            }
        }
    }
    Expect(uniqueDark && uniqueLight, "40 model colors stay unique");
    for (bool lightTheme : {false, true}) {
        for (int i = 0; i < 8; ++i) {
            for (int j = i + 1; j < 8; ++j) {
                const COLORREF a = SeriesModelColor(i, lightTheme);
                const COLORREF b = SeriesModelColor(j, lightTheme);
                const int r = static_cast<int>(GetRValue(a)) - GetRValue(b);
                const int g = static_cast<int>(GetGValue(a)) - GetGValue(b);
                const int blue = static_cast<int>(GetBValue(a)) - GetBValue(b);
                Expect(r * r + g * g + blue * blue >= 80 * 80,
                    "benchmark model colors have visibly separated RGB values");
            }
        }
    }
    Expect(SeriesModelColor(0, false) != SeriesModelColor(12, false), "index 12 does not reuse index 0");
}

void TestSharePixels() {
    const std::vector<uint8_t> background{100, 120, 140, 7};
    std::vector<uint8_t> result;
    const auto composite = [&](const std::vector<uint8_t>& widget) {
        GlassRenderer::CompositeSharePixels(background.data(), 4, widget.data(), 4,
            1, 1, 0, &result);
    };
    composite({10, 20, 30, 255});
    Expect(result == std::vector<uint8_t>({10, 20, 30, 255}),
        "share opaque pixel replaces backdrop");
    composite({0, 0, 0, 0});
    Expect(result == std::vector<uint8_t>({100, 120, 140, 255}),
        "share transparent pixel preserves backdrop and forces opaque alpha");
    composite({20, 40, 60, 128});
    Expect(result == std::vector<uint8_t>({70, 100, 130, 255}),
        "share half alpha blends premultiplied channels with rounding");
    composite({250, 240, 230, 128});
    Expect(result == std::vector<uint8_t>({255, 255, 255, 255}),
        "share channels clamp instead of wrapping");

    // Padded rows exercise both source strides as well as margin placement.
    const std::vector<uint8_t> paddedBackground{
        1,2,3,4, 5,6,7,8, 9,10,11,12, 99,99,99,99,
        13,14,15,16, 17,18,19,20, 21,22,23,24, 99,99,99,99,
        25,26,27,28, 29,30,31,32, 33,34,35,36, 99,99,99,99,
        37,38,39,40, 41,42,43,44, 45,46,47,48, 99,99,99,99};
    const std::vector<uint8_t> widget{50,60,70,255, 99,99,99,99,
        80,90,100,255, 99,99,99,99};
    GlassRenderer::CompositeSharePixels(paddedBackground.data(), 16, widget.data(), 8,
        1, 2, 1, &result);
    Expect(result == std::vector<uint8_t>({
        1,2,3,255, 5,6,7,255, 9,10,11,255,
        13,14,15,255, 50,60,70,255, 21,22,23,255,
        25,26,27,255, 80,90,100,255, 33,34,35,255,
        37,38,39,255, 41,42,43,255, 45,46,47,255}),
        "share margin surrounds widget and respects padded source strides");
}

void TestPkce() {
    const PkceMaterial material = MakePkceMaterial();
    Expect(material.verifier.size() >= 32 && material.challenge.size() == 43, "pkce sizes");
    std::string access;
    std::string refresh;
    std::string idToken;
    Expect(ParseOAuthTokenJson("{\"access_token\":\"a\",\"refresh_token\":\"r\",\"id_token\":\"i\"}", &access, &refresh, &idToken), "parse token");
    Expect(access == "a" && refresh == "r" && idToken == "i", "token fields");
    Expect(!ParseOAuthTokenJson("{\"refresh_token\":\"r\"}", &access, &refresh, &idToken), "token without access is rejected");
}

}  // namespace

int main() {
    TestSharePixels();
    TestAccounts();
    TestUsageWindows();
    TestResetStatus();
    TestEstimate();
    TestSessions();
    TestGrok();
    TestProxyAndUpdate();
    TestPkce();
    TestModelNameQuery();
    TestGeminiModelIq();
    std::cout << "failures=" << gFailures << "\n";
    return gFailures == 0 ? 0 : 1;
}
