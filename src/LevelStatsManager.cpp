#include "LevelStatsManager.hpp"

#include <Geode/binding/GJAccountManager.hpp>
#include <Geode/binding/GJGameLevel.hpp>
#include <Geode/binding/GameLevelManager.hpp>
#include <Geode/binding/GameStatsManager.hpp>
#include <Geode/binding/LevelInfoLayer.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/cocos/CCDirector.h>
#include <Geode/cocos/layers_scenes_transitions_nodes/CCScene.h>
#include <Geode/cocos/support/zip_support/ZipUtils.h>
#include <Geode/loader/Dirs.hpp>
#include <Geode/loader/Log.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/base64.hpp>
#include <Geode/utils/general.hpp>
#include <Geode/utils/string.hpp>
#include <matjson.hpp>
#include <asp/fs.hpp>
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <cmath>
#include <cstdlib>
#include <utility>
#include <vector>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#ifdef __APPLE__
#include <CommonCrypto/CommonCryptor.h>
#endif

using namespace geode;
namespace file = geode::utils::file;

namespace {
using Json = matjson::Value;

struct Node {
    char type = 0;
    std::string_view body;
};

void skipSpace(std::string_view& input) {
    auto p = input.find_first_not_of(" \r\n\t");
    input.remove_prefix(std::min(p, input.size()));
}

Node readNode(std::string_view& input, int depth = 0) {
    skipSpace(input);
    auto end = input.find('>');
    if (depth > 64 || !input.starts_with('<') || end == std::string_view::npos || end < 2)
        throw std::runtime_error("Invalid plist element");
    auto tag = input.substr(1, end-1);
    input.remove_prefix(end+1);
    if (tag.ends_with('/')) return {tag.front(), {}};
    tag = tag.substr(0,tag.find_first_of(" \t\r\n"));
    if (tag.empty() || tag.front() == '/') throw std::runtime_error("Invalid plist tag");
    auto start = input;
    if (tag == "d" || tag == "dict" || tag == "plist") {
        skipSpace(input);
        while (!input.starts_with("</")) {
            readNode(input, depth+1);
            skipSpace(input);
        }
    } else {
        auto next = input.find('<');
        if (next == std::string_view::npos) throw std::runtime_error("Truncated plist");
        input.remove_prefix(next);
    }
    auto body = start.substr(0,start.size()-input.size());
    if (!input.starts_with("</") || input.substr(2,tag.size()) != tag ||
        input.size() <= tag.size()+2 || input[tag.size()+2] != '>')
        throw std::runtime_error("Mismatched plist tag");
    input.remove_prefix(tag.size()+3);
    return {tag.front(),body};
}

template<class F> void pairs(Node dict, F visit) {
    if (!dict.type) return;
    if (dict.type != 'd') throw std::runtime_error("Invalid save dictionary");
    auto input = dict.body;
    skipSpace(input);
    while (!input.empty()) {
        auto key = readNode(input);
        if (key.type != 'k') throw std::runtime_error("Invalid save key");
        visit(std::string(key.body),readNode(input));
        skipSpace(input);
    }
}

Json value(Node n) {
    switch (n.type) {
        case 't': return true;
        case 'f': return false;
        case 'i': {
            auto parsed = geode::utils::numFromString<std::int64_t>(n.body);
            if (!parsed) throw std::runtime_error("Invalid save integer");
            return Json(parsed.unwrap());
        }
        case 'r': {
            auto parsed = geode::utils::numFromString<double>(n.body);
            if (!parsed || !std::isfinite(parsed.unwrap())) throw std::runtime_error("Invalid save number");
            double d = parsed.unwrap();
            if (std::abs(d) < 9e15 && std::trunc(d) == d) return Json(std::int64_t(d));
            return d;
        }
        case 's': return Json(n.body);
        case 'd': {
            auto obj = Json::object();
            pairs(n, [&](auto k, Node v) { if (auto j = value(v); !j.isNull()) obj[k] = j; });
            if (obj.size()) return obj;
        }
    }
    return nullptr;
}

void appendJson(std::string& output, Json const& item, int depth) {
    bool object = item.isObject();
    if (!object && !item.isArray()) {
        output += item.dump(matjson::NO_INDENTATION);
        return;
    }
    output += object ? '{' : '[';
    bool first = true;
    for (auto const& child : item) {
        if (!first) output += ',';
        first = false;
        output += '\n';
        output.append((depth+1)*2,' ');
        if (object) {
            output += Json(child.getKey().value()).dump();
            output += ": ";
        }
        appendJson(output, child, depth+1);
    }
    if (!first) {
        output += '\n';
        output.append(depth*2,' ');
    }
    output += object ? '}' : ']';
}

int fieldInt(Json const& row, std::string_view name) {
    return static_cast<int>(row[name].asInt().unwrapOr(0));
}

int number(std::string_view s) {
    return geode::utils::numFromString<int>(s).unwrapOr(0);
}

struct Metadata {
    std::array<std::unordered_map<std::string,Json>,5> coins;
    std::unordered_set<std::string> likes, dislikes, rated, demons, reports;

    explicit Metadata(std::unordered_map<std::string,Node>& root) {
        pairs(root["GLM_12"], [&](std::string key, Node) {
            auto pos = key.find('_');
            if (pos == std::string::npos || key.substr(pos,3) != "_1_") return;
            auto end = key.find('_', pos+3);
            if (end != std::string::npos && end+1 < key.size())
                (key[end+1]=='1' ? likes : dislikes).insert(key.substr(pos+3, end-pos-3));
        });
        pairs(root["GLM_13"], [&](std::string k,Node){ rated.insert(k); });
        pairs(root["GLM_14"], [&](std::string k,Node){ reports.insert(k); });
        pairs(root["GLM_15"], [&](std::string k,Node){ demons.insert(k); });
        for (std::string_view section : {"GS_value", "GS_3", "GS_4"}) {
            pairs(root[std::string(section)], [&](std::string k, Node v) {
                bool official = section == "GS_value";
                if (official) {
                    if (!k.starts_with("unique_")) return;
                    k.erase(0,7);
                }
                auto sep = k.find('_');
                if (sep == std::string::npos) return;
                auto next = k.find('_', sep + 1);
                auto token = std::string_view(k).substr(sep + 1, next - sep - 1);
                int coin = number(token);
                if (coin < 1 || coin > 3) return;
                auto index = static_cast<std::size_t>(coin - 1);
                auto suffix = next == std::string::npos ? "" : k.substr(next+1);
                int group = official ? 0 : suffix=="g" ? 3 : !suffix.empty() ? 2 : 1;
                if (section == "GS_4") {
                    if (group != 1) return;
                    group = 4;
                }
                auto& list = coins[group][k.substr(0,sep)];
                if (!list.isArray()) list = Json::array();
                while (list.size() < (official ? index + 1 : 3u))
                    list.push(official ? Json(nullptr) : Json(false));
                list[index] = !official || v.body == "1";
            });
        }
    }
};

constexpr std::string_view difficulties[] = {"Unrated","Easy","Normal","Hard","Harder","Insane","Demon"};
template<std::size_t N> Json label(std::string_view const (&labels)[N], int i) {
    return i >= 0 && std::size_t(i) < N ? Json(labels[i]) : Json(nullptr);
}

Json fields(Node level, bool& hasData) {
    static const std::unordered_map<std::string,std::string> names = {
        {"k1", "id"},
        {"k2", "name"},
        {"k3", "description"},
        {"k4", "levelData"},
        {"k5", "author"},
        {"k6", "playerID"},
        {"k7", "difficulty"},
        {"k8", "officialSongID"},
        {"k9", "ratingScore1"},
        {"k10", "ratingScore2"},
        {"k11", "downloads"},
        {"k12", "completions"},
        {"k13", "editable"},
        {"k14", "verified"},
        {"k15", "uploaded"},
        {"k16", "version"},
        {"k17", "gameVersion"},
        {"k18", "attempts"},
        {"k19", "percentage"},
        {"k20", "practicePercentage"},
        {"k21", "levelType"},
        {"k22", "likes"},
        {"k23", "length"},
        {"k24", "dislikes"},
        {"k25", "demon"},
        {"k26", "stars"},
        {"k27", "featuredPosition"},
        {"k33", "auto"},
        {"k34", "replayData"},
        {"k35", "deletedFromSaved"},
        {"k36", "jumps"},
        {"k37", "secretCoinsToUnlock"},
        {"k38", "levelUnlocked"},
        {"k39", "roughLevelSize"},
        {"k41", "password"},
        {"k42", "copiedID"},
        {"k43", "twoPlayer"},
        {"k45", "customSongID"},
        {"k46", "revision"},
        {"k47", "edited"},
        {"k48", "objects"},
        {"k50", "binaryVersion"},
        {"k60", "accountID"},
        {"k61", "firstCoinCollected"},
        {"k62", "secondCoinCollected"},
        {"k63", "thirdCoinCollected"},
        {"k64", "totalCoins"},
        {"k65", "verifiedCoins"},
        {"k66", "requestedStars"},
        {"k67", "extraString"},
        {"k68", "antiCheatTriggered"},
        {"k69", "large"},
        {"k71", "manaOrbPercentage"},
        {"k72", "ldm"},
        {"k73", "ldmEnabled"},
        {"k74", "timelyID"},
        {"k75", "epic"},
        {"k76", "demonType"},
        {"k77", "isGauntlet"},
        {"k78", "isGauntlet2"},
        {"k79", "unlisted"},
        {"k80", "editorTime"},
        {"k81", "totalEditorTime"},
        {"k82", "favorited"},
        {"k83", "savedLevelIndex"},
        {"k84", "folder"},
        {"k85", "clicks"},
        {"k86", "bestAttemptTime"},
        {"k87", "classicLeaderboardSeed"},
        {"k88", "scores"},
        {"k89", "leaderboardValid"},
        {"k90", "leaderboardPercentage"},
        {"k94", "friendsOnly"},
        {"k95", "ticksToComplete"},
        {"k104", "usedSongs"},
        {"k105", "usedSFX"},
        {"k107", "bestTime"},
        {"k108", "bestPoints"},
        {"k109", "localTimes"},
        {"k110", "localScores"},
        {"k111", "platformerLeaderboardSeed"},
        {"k112", "disableShake"},
        {"kI1", "editorCameraX"},
        {"kI2", "editorCameraY"},
        {"kI3", "editorCameraZoom"},
        {"kI4", "editorBuildTabPage"},
        {"kI5", "editorBuildTabCategory"},
        {"kI6", "editorRecentPages"},
        {"kI7", "editorLayer"},
    };
    Json row = Json::object();
    pairs(level,[&](std::string key, Node v) {
        if (key == "kCEK") return;
        auto it = names.find(key);
        auto name = it == names.end() ? key : it->second;
        if (key == "k4" && !v.body.empty()) {
            hasData = true;
            return;
        }
        auto val = value(v);
        if (key == "k3") {
            if (v.body.size() < 4) return;
            std::string description;
            for (unsigned char c : geode::utils::base64::decodeString(v.body).unwrapOr(std::string(v.body))) {
                if (c >= 128) {
                    description += char(192 | (c >> 6));
                    c = 128 | (c & 63);
                }
                description += char(c);
            }
            val = std::move(description);
        }
        if (key == "k7") {
            auto difficulty = number(v.body);
            val = difficulty ? label(difficulties, difficulty) : Json(nullptr);
        }
        if (key == "k21") val = label({"official","local","saved","online"},number(v.body)-1);
        if (key == "k23") val = label({"Tiny","Short","Medium","Long","XL","Platformer"},number(v.body));
        if (key == "k75") val = label({"None","Epic","Legendary","Mythic"},number(v.body));
        if (!val.isNull()) row[name] = std::move(val);
    });
    return row;
}

Json rewards(Json const& row, int group, int stars, bool completed) {
    constexpr int amounts[] = {0,0,50,75,125,175,225,275,350,425,500};
    Json result = Json::object();
    if (group && stars >= 150) return result;
    std::int64_t orbs = row["demon"].asBool().unwrapOr(false) ? 500 : !group ? (stars+1LL)*25 :
        stars <= 10 ? amounts[stars] : 0;
    double progress = fieldInt(row,"manaOrbPercentage")/100.0;
    result[row["platformer"].asBool().unwrapOr(false) ? "moons":"stars"] = matjson::makeObject({
        {"total",stars},{"current",completed ? stars : 0}});
    if (orbs) {
        auto partial = orbs*4/5;
        result["orbs"] = matjson::makeObject({{"total",orbs},{"fromProgress",partial},{"fromComplete",orbs-partial},
            {"current",progress >= 1 ? orbs : std::int64_t(std::floor(partial*progress))}});
    }
    if (group >= 2 && stars <= 10)
        result["diamonds"] = matjson::makeObject({{"total",stars+2},{"current",int(std::ceil((stars+2)*progress))}});
    return result;
}

Json levelRow(Node level, std::string const& key, int group, Metadata const& meta) {
    bool hasData = false;
    auto row = fields(level,hasData);
    auto id = geode::utils::numToString(fieldInt(row,"id"));
    int timely = fieldInt(row,"timelyID");
    row["type"] = group == 2 && timely >= 100000 ? (timely >= 200000 ? "Event":"Weekly") :
        std::array{"Official","Online","Daily","Gauntlet"}[group];
    int progress = fieldInt(row,"percentage");
    bool done = progress >= 100;
    if (row.contains("percentage")) row["completed"] = progress ? Json(done) : Json(0);
    int stars = fieldInt(row,"stars");
    if (stars) {
        Json diff = row.contains("difficulty") ? row["difficulty"] :
            label({"Unrated","Auto","Easy","Normal","Hard","Hard","Harder","Harder","Insane","Insane","Demon"},stars);
        if (!diff.isNull()) row["estimatedDifficulty"] = diff;
    }
    if (int demon = fieldInt(row,"demonType")) {
        auto d = label({"Unknown","Hard","Unknown","Easy","Medium","Insane","Extreme"},demon);
        if (!d.isNull()) row["demonDifficulty"] = d;
    }
    int rating = fieldInt(row,"ratingScore2");
    if (!row.contains("difficulty") && rating) {
        if (std::as_const(row)["auto"].asBool().unwrapOr(false)) row["difficulty"] = "Auto";
        else if (std::as_const(row)["demon"].asBool().unwrapOr(false)) row["difficulty"] = row.contains("demonDifficulty") ?
            row["demonDifficulty"].asString().unwrap() + " Demon" : "Demon";
        else if (rating > 0 && rating <= 50 && rating%10 == 0) row["difficulty"] = difficulties[rating/10];
    }
    row["liked"] = meta.likes.contains(id);
    row["disliked"] = meta.dislikes.contains(id);
    row["ratedStars"] = meta.rated.contains(id);
    row["ratedDemon"] = meta.demons.contains(id);
    row["reported"] = meta.reports.contains(id);
    row["platformer"] = std::as_const(row)["length"].asString().unwrapOr("") == "Platformer";
    auto const& coins = meta.coins[group].contains(id) || !group ? meta.coins[group] : meta.coins[4];
    int found = 0;
    if (auto it = coins.find(id); it != coins.end()) {
        row["collectedCoins"] = it->second;
        for (auto const& coin : it->second) found += coin.asBool().unwrapOr(false);
    }
    if (hasData) {
        row["hasLevelData"] = true;
        row["rawSaveIndex"] = id+"_"+geode::utils::numToString(group);
    }
    if (done) row["foundCoins"] = found;
    if (!group && key != "1" && std::as_const(row)["name"].asString().unwrapOr("") == "Stereo Madness") row["buggedID"] = key;
    if (stars > 0) row["rewards"] = rewards(row,group,stars,done);
    return row;
}

std::uint32_t indexOf(std::string_view s) {
    if (s.empty() || (s.size() > 1 && s.front() == '0') ||
        s.find_first_not_of("0123456789") != std::string_view::npos)
        return UINT32_MAX;
    return geode::utils::numFromString<std::uint32_t>(s).unwrapOr(UINT32_MAX);
}

std::string fromPlist(std::string_view xml) {
    skipSpace(xml);
    if (xml.starts_with("<?xml")) {
        auto pos = xml.find("?>");
        if (pos == std::string_view::npos) throw std::runtime_error("Invalid XML declaration");
        xml.remove_prefix(pos+2);
    }
    auto plist = readNode(xml);
    if (plist.type != 'p') throw std::runtime_error("Invalid plist");
    std::unordered_map<std::string,Node> root;
    pairs(readNode(plist.body), [&](std::string k,Node v){root[k]=v;});
    if (!root.contains("GS_value") && !root.contains("GLM_01") && !root.contains("GLM_03"))
        throw std::runtime_error("Not a Geometry Dash save");
    Metadata meta(root);
    std::string result = "[";
    int group = 0;
    for (auto section : {"GLM_01","GLM_03","GLM_10","GLM_16"}) {
        std::vector<std::pair<std::string,Node>> entries;
        pairs(root[section],[&](std::string k,Node n){
            if (n.type != 'd') throw std::runtime_error("Invalid level entry");
            entries.emplace_back(std::move(k),n);
        });
        std::stable_sort(entries.begin(),entries.end(),[](auto const& a,auto const& b) {
            return indexOf(a.first) < indexOf(b.first);
        });
        for (auto const& [key,n] : entries) {
            result += result.size() == 1 ? "\n  " : ",\n  ";
            appendJson(result,levelRow(n,key,group,meta),1);
        }
        ++group;
    }
    result += result.size() == 1 ? "]" : "\n]";
    return result;
}

bool busy = false;

std::string decode(std::string bytes) {
    if (bytes.starts_with("<?xml") || bytes.starts_with("<plist")) return bytes;
#ifdef __APPLE__
    if (bytes.size() % 16 == 0) {
        constexpr char key[] = "ipu9TUv54yv]isFMh5@;t.5w34E2Ry@{";
        std::string xml(bytes.size(), '\0');
        std::size_t size = 0;
        if (CCCrypt(kCCDecrypt, kCCAlgorithmAES, kCCOptionECBMode, key, 32, nullptr,
                    bytes.data(), bytes.size(), xml.data(), xml.size(), &size) == kCCSuccess) {
            auto end = xml.find("</plist>");
            if (end != std::string::npos) {
                xml.resize(end + 8);
                return xml;
            }
        }
    }
#endif
    bool encrypted = !bytes.starts_with("H4sI");
    return cocos2d::ZipUtils::decompressString(bytes, encrypted, 11);
}

template <class Work, class Callback>
void runWorker(Work work, Callback callback) {
    async::runtime().spawnBlocking<void>([work = std::move(work), callback = std::move(callback)]() mutable {
        auto result = work();
        queueInMainThread([result = std::move(result), callback = std::move(callback)]() mutable {
            callback(std::move(result));
        });
    });
}

file::PickResult writeExport(asp::fs::Path path, std::string const& json) {
    try {
        log::debug("Level export: writing {} bytes", json.size());
#if defined(GEODE_IS_WINDOWS) || defined(GEODE_IS_MACOS)
        auto written = file::writeStringSafe(path, json);
#else
        auto written = file::writeString(path, json);
#endif
        if (!written) return Err("Cannot write JSON: {}", written.unwrapErr().toString());
#ifdef GEODE_IS_MOBILE
        auto size = asp::fs::fileSize(path);
        if (!size || size.unwrap() != json.size())
            return Err("Could not verify the exported JSON in Leaderboard Tools");
#endif
        return Ok(std::optional{std::move(path)});
    } catch (std::exception const& e) {
        return Err("Level export failed: {}", e.what());
    }
}

void chooseDestination(std::string filename, std::string json, LevelStatsManager::Completion finish) {
#ifdef GEODE_IS_MOBILE
    auto saveDir = dirs::getSaveDir();
    auto baseDir = saveDir.parent();
    if (!baseDir) return finish(Err("Cannot locate the launcher directory"));
    auto folder = baseDir->toPath() / "Leaderboard Tools";
    runWorker([folder, filename = std::move(filename), json = std::move(json)]() -> file::PickResult {
        auto created = file::createDirectoryAll(folder);
        if (!created) return Err("Cannot create export folder: {}", created.unwrapErr().toString());
        return writeExport(folder / filename, json);
    }, [folder, finish = std::move(finish)](file::PickResult result) mutable {
        if (result) {
#ifdef GEODE_IS_IOS
            auto opened = file::openFolder(utils::string::replace(folder.string(), " ", "%20"));
#else
            auto opened = file::openFolder(folder);
#endif
            if (!opened) log::warn("Export saved, but could not open {}", folder.string());
        }
        finish(std::move(result));
    });
#else
    file::FilePickOptions options;
    options.defaultPath = asp::fs::Path(filename);
#ifdef GEODE_IS_MACOS
    auto home = std::getenv("HOME");
    auto dir = home ? asp::fs::Path(home) : dirs::getSaveDir();
    if ((dir / "Downloads").isDir()) dir = dir / "Downloads";
    options.defaultPath = dir / filename;
#endif
    options.filters = {{"JSON", {"*.json"}}};
    async::spawn(file::pick(file::PickMode::SaveFile, std::move(options)),
        [json = std::move(json), finish = std::move(finish)](file::PickResult result) mutable {
            if (!result || !result.unwrap()) return finish(std::move(result));
            auto path = std::move(result).unwrap().value();
#if defined(GEODE_IS_WINDOWS) || defined(GEODE_IS_MACOS)
            if (!path.hasExtension()) {
                path.replaceExtension("json");
                if (path.exists()) return finish(Err("Select the existing .json file to confirm replacement"));
            }
            if (path.extension() != "json" && path.extension() != "JSON")
                return finish(Err("Please choose a .json file"));
#endif
            runWorker([path = std::move(path), json = std::move(json)]() mutable {
                return writeExport(std::move(path), json);
            }, std::move(finish));
        });
#endif
}
}

void LevelStatsManager::extractLevels(Completion completion) {
    if (busy) {
        if (completion) completion(Err("Export already in progress"));
        return;
    }
    auto username = GJAccountManager::get()->m_username;
    if (username.empty() || username.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_- ") != std::string::npos)
        username = "player";
    auto filename = username + "_levels.json";
    busy = true;
    auto finish = [cb = std::move(completion)](file::PickResult result) mutable {
        busy = false;
        if (!result) log::error("{}", result.unwrapErr());
        if (cb) cb(std::move(result));
    };

    auto source = dirs::getSaveDir() / "CCGameManager.dat";
    runWorker([source = std::move(source)] {
        auto save = file::readBinary(source);
#ifdef GEODE_IS_IOS
        if (!save && !source.exists()) {
            auto dir = dirs::getSaveDir();
            if (auto parent = dir.parent())
                save = file::readBinary(parent->toPath() / "CCGameManager.dat");
        }
#endif
        return save;
    }, [filename = std::move(filename), finish = std::move(finish)](auto save) mutable {
        if (!save) return finish(Err("Cannot read CCGameManager.dat: {}", save.unwrapErr().toString()));
        if (save.unwrap().empty()) return finish(Err("CCGameManager.dat is empty"));
        std::string xml;
        try {
            auto const& bytes = save.unwrap();
            log::debug("Level export: decoding {} bytes", bytes.size());
            xml = decode(std::string(bytes.begin(), bytes.end()));
        } catch (std::exception const& e) {
            return finish(Err("Cannot decode save: {}", e.what()));
        }
        if (xml.empty()) return finish(Err("Cannot decode CCGameManager.dat"));

        runWorker([xml = std::move(xml)]() -> Result<std::string> {
            try {
                auto json = fromPlist(xml);
                if (json.empty()) return Err("Generated JSON is empty");
                return Ok(std::move(json));
            } catch (std::exception const& e) {
                return Err("Cannot generate JSON: {}", e.what());
            }
        }, [filename = std::move(filename), finish = std::move(finish)](Result<std::string> json) mutable {
            if (!json) return finish(Err(std::move(json).unwrapErr()));
            chooseDestination(std::move(filename), std::move(json).unwrap(), std::move(finish));
        });
    });
}

Result<> LevelStatsManager::uncompleteLevel() {
    if (auto play = PlayLayer::get()) return uncompleteLevel(play->m_level);
    auto scene = cocos2d::CCDirector::sharedDirector()->getRunningScene();
    auto info = scene ? scene->getChildByType<LevelInfoLayer>() : nullptr;
    return uncompleteLevel(info ? info->m_level : nullptr);
}

Result<> LevelStatsManager::uncompleteLevel(GJGameLevel* level) {
    if (!level) return Err("No level selected");
    if (level->m_levelType != GJLevelType::Saved || level->m_levelID.value() <= 0)
        return Err("Only saved online levels can be reset");

    auto levels = GameLevelManager::get();
    auto stats = GameStatsManager::get();
    if (!levels || !stats || !stats->m_completedLevels ||
        !stats->m_verifiedUserCoins || !stats->m_pendingUserCoins)
        return Err("Level statistics are unavailable");

    auto saved = levels->getSavedLevel(level);
    if (!saved || saved->m_levelID.value() != level->m_levelID.value() ||
        saved->m_dailyID.value() != level->m_dailyID.value() ||
        saved->m_gauntletLevel != level->m_gauntletLevel)
        return Err("Matching saved level not found");

    int daily = saved->m_dailyID.value();
    auto id = utils::numToString(daily > 0 ? daily : saved->m_levelID.value());
    auto scores = daily > 0 ? stats->m_timelyCurrencyScores :
        saved->m_gauntletLevel ? stats->m_gauntletCurrencyScores : stats->m_onlineCurrencyScores;
    if (!scores) return Err("Level orb statistics are unavailable");

    auto subtract = [stats](char const* key, int amount) {
        if (amount > 0) stats->setStat(key, std::max(0, stats->getStat(key) - amount));
    };

    if (scores->objectForKey(id)) {
        int awarded = stats->getAwardedCurrencyForLevel(saved);
        scores->removeObjectForKey(id);
        subtract("14", awarded);
        subtract("22", awarded);
    }

    if (stats->hasCompletedLevel(saved)) {
        std::string prefix = daily > 0 ? "d" : level->m_gauntletLevel ? "g" : "";
        auto completed = stats->m_completedLevels;
        bool earnedStars = completed->objectForKey(prefix + "star_" + id) != nullptr;
        bool earnedDemon = completed->objectForKey(prefix + "demon_" + id) != nullptr;
        stats->uncompleteLevel(saved);
        subtract("4", 1);
        if (earnedStars) subtract(level->isPlatformer() ? "28" : "6", level->m_stars.value());
        if (earnedDemon) subtract("5", 1);

        int verified = 0;
        for (int i = 1; i <= std::min(level->m_coins, 3); ++i) {
            std::string key = level->getCoinKey(i);
            if (stats->m_verifiedUserCoins->objectForKey(key)) {
                stats->m_verifiedUserCoins->removeObjectForKey(key);
                ++verified;
            }
            stats->m_pendingUserCoins->removeObjectForKey(key);
        }
        subtract("12", verified);
    }

    auto reset = [](GJGameLevel* target) {
        target->m_normalPercent = 0;
        target->m_newNormalPercent2 = 0;
        target->m_practicePercent = 0;
        target->m_orbCompletion = 0;
        target->m_clicks = 0;
        target->m_attemptTime = 0;
        target->m_personalBests.clear();
        target->m_platformerSeed = 0;
        target->m_bestTime = 0;
        target->m_bestPoints = 0;
        target->m_localBestTimes.clear();
        target->m_localBestPoints.clear();
        target->m_savedTime = false;
        target->m_savedPoints = false;
    };
    reset(saved);
    if (saved != level) reset(level);
    levels->saveLevel(saved);
    return Ok();
}
