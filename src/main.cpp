#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/cocos.hpp>
#include <Geode/utils/general.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <fstream>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace geode::prelude;

namespace {
constexpr char GD_URL[] = "https://www.boomlings.com/database/getGJLevels21.php";
constexpr char GD_SECRET[] = "Wmfd2893gb7"; // public game secret
constexpr int CATEGORY_COUNT = 11;
constexpr int FAST_DELAY = 2;  // seconds between requests
constexpr int MAX_DELAY = 30;  // slowest pace after repeated rate limits

struct Category { const char* name; const char* diff; int demonFilter; };

constexpr std::array<Category, CATEGORY_COUNT> CATEGORIES{{
    {"Auto", "-3", 0}, {"Easy", "1", 0}, {"Normal", "2", 0}, {"Hard", "3", 0},
    {"Harder", "4", 0}, {"Insane", "5", 0}, {"Easy Demon", "-2", 1},
    {"Medium Demon", "-2", 2}, {"Hard Demon", "-2", 3},
    {"Insane Demon", "-2", 4}, {"Extreme Demon", "-2", 5}
}};

struct Progress { int page = 0; int total = 0; bool done = false; };

struct Level {
    std::string id, name, creator, song;
    int category = 0, stars = 0, coins = 0, verifiedCoins = 0;
    int downloads = 0, likes = 0, length = 0, objects = 0;
    int featured = 0, epic = 0;
};

std::vector<std::string> split(std::string const& value, std::string const& delimiter) {
    std::vector<std::string> out;
    size_t start = 0;
    while (true) {
        auto end = value.find(delimiter, start);
        if (end == std::string::npos) break;
        out.push_back(value.substr(start, end - start));
        start = end + delimiter.size();
    }
    out.push_back(value.substr(start));
    return out;
}

using Fields = std::unordered_map<std::string, std::string>;

Fields parseFields(std::string const& raw, std::string const& delimiter) {
    Fields out;
    auto parts = split(raw, delimiter);
    for (size_t i = 0; i + 1 < parts.size(); i += 2) out[parts[i]] = parts[i + 1];
    return out;
}

int toInt(std::string const& value, int fallback = 0) {
    return geode::utils::numFromString<int>(value).unwrapOr(fallback);
}

std::string safeText(std::string value) {
    for (auto& c : value) {
        if (c == '\t' || c == '\n' || c == '\r' || c == '<' || c == '>') c = ' ';
    }
    return value;
}

// Works out the category from a level's own data (used for the newest-rated check)
int categoryOf(Fields& f) {
    if (f["25"] == "1") return 0;
    if (f["17"] == "1") {
        switch (toInt(f["43"])) {
            case 3: return 6;
            case 4: return 7;
            case 5: return 9;
            case 6: return 10;
            default: return 8;
        }
    }
    int divisor = toInt(f["8"]);
    int face = divisor > 0 ? toInt(f["9"]) / divisor : 0;
    return face >= 1 && face <= 5 ? face : -1;
}

class LevelDex : public CCObject {
public:
    std::array<Progress, CATEGORY_COUNT> progress;
    std::unordered_map<std::string, Level> levels;
    std::unordered_set<std::string> completed;
    std::vector<std::string> newest;
    std::string status = "Starting...";

    static LevelDex& get() {
        static auto instance = new LevelDex(); // lives as long as the game
        return *instance;
    }

    void start() {
        if (m_started) return;
        m_started = true;
        load();
        importCompletions();
        m_delay = std::clamp(Mod::get()->getSavedValue<int>("v2-delay", FAST_DELAY), FAST_DELAY, MAX_DELAY);
        // Global scheduler: keeps ticking in menus, the editor and gameplay
        CCDirector::sharedDirector()->getScheduler()->scheduleSelector(
            schedule_selector(LevelDex::tick), this, .25f, false
        );
    }

    // Marks a level done if the game's own save says you've beaten it
    void checkGameSave(std::string const& id) {
        int levelID = toInt(id);
        auto stats = GameStatsManager::sharedState();
        if (stats->hasCompletedOnlineLevel(levelID) || stats->hasCompletedGauntletLevel(levelID)) {
            completed.insert(id);
        }
    }

    // Picks up clears from before the mod was installed
    void importCompletions() {
        for (auto const& [id, level] : levels) checkGameSave(id);

        // Daily, weekly and gauntlet clears can be stored on the saved level instead
        auto manager = GameLevelManager::sharedState();
        for (auto dict : {manager->m_onlineLevels, manager->m_dailyLevels, manager->m_gauntletLevels}) {
            if (!dict) continue;
            for (auto [key, value] : CCDictionaryExt<std::string, CCObject*>(dict)) {
                auto level = typeinfo_cast<GJGameLevel*>(value);
                if (!level) continue;
                int percent = level->m_normalPercent;
                int levelID = level->m_levelID;
                if (percent >= 100 && levelID > 0) completed.insert(std::to_string(levelID));
            }
        }
    }

    void recordCompletion(int levelID) {
        if (levelID <= 0) return;
        auto id = std::to_string(levelID);
        if (!completed.insert(id).second) return;
        std::ofstream file((Mod::get()->getSaveDir() / "completed.txt").string(), std::ios::app);
        file << id << '\n';
    }

private:
    bool m_started = false;
    bool m_inFlight = false;
    int m_category = 0;
    int m_requests = 0;
    int m_delay = FAST_DELAY;
    std::chrono::steady_clock::time_point m_next = std::chrono::steady_clock::now();

    static std::string serialize(Level const& l) {
        return fmt::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}",
            l.id, l.category, l.name, l.creator, l.song, l.stars, l.coins,
            l.verifiedCoins, l.downloads, l.likes, l.length, l.objects, l.featured, l.epic);
    }

    void load() {
        for (int i = 0; i < CATEGORY_COUNT; ++i) {
            auto key = fmt::format("v2-scan-{}", i);
            progress[i].page = Mod::get()->getSavedValue<int>(key + "-page", 0);
            progress[i].total = Mod::get()->getSavedValue<int>(key + "-total", 0);
            progress[i].done = Mod::get()->getSavedValue<bool>(key + "-done", false);
        }

        auto path = (Mod::get()->getSaveDir() / "levels-v2.tsv").string();
        size_t lines = 0;
        std::string line;
        {
            std::ifstream file(path);
            while (std::getline(file, line)) {
                ++lines;
                auto p = split(line, "\t");
                if (p.size() != 14) continue;
                Level l{p[0], p[2], p[3], p[4], toInt(p[1], -1), toInt(p[5]), toInt(p[6]),
                    toInt(p[7]), toInt(p[8]), toInt(p[9]), toInt(p[10]), toInt(p[11]),
                    toInt(p[12]), toInt(p[13])};
                if (l.category >= 0 && l.category < CATEGORY_COUNT) levels[l.id] = l;
            }
        }
        // Updates are appended, so tidy away old duplicate lines once per launch
        if (lines > levels.size()) {
            std::ofstream file(path, std::ios::trunc);
            for (auto const& [id, level] : levels) file << serialize(level) << '\n';
        }

        std::ifstream done((Mod::get()->getSaveDir() / "completed.txt").string());
        while (std::getline(done, line)) {
            if (!line.empty()) completed.insert(line);
        }
    }

    void saveProgress(int i) {
        auto key = fmt::format("v2-scan-{}", i);
        Mod::get()->setSavedValue<int>(key + "-page", progress[i].page);
        Mod::get()->setSavedValue<int>(key + "-total", progress[i].total);
        Mod::get()->setSavedValue<bool>(key + "-done", progress[i].done);
    }

    // Next unfinished category, rotating so every bar moves. -1 if all are done
    int nextCategory() {
        for (int i = 0; i < CATEGORY_COUNT; ++i) {
            int c = (m_category + i) % CATEGORY_COUNT;
            if (!progress[c].done) {
                m_category = (c + 1) % CATEGORY_COUNT;
                return c;
            }
        }
        // Full pass finished: start again after 24 hours (survives restarts)
        auto now = static_cast<int64_t>(std::time(nullptr));
        auto finished = Mod::get()->getSavedValue<int64_t>("v2-finished-at", 0);
        if (finished == 0) {
            Mod::get()->setSavedValue<int64_t>("v2-finished-at", now);
        } else if (now - finished >= 24 * 60 * 60) {
            for (int i = 0; i < CATEGORY_COUNT; ++i) {
                progress[i].page = 0;
                progress[i].done = false;
                saveProgress(i);
            }
            Mod::get()->setSavedValue<int64_t>("v2-finished-at", 0);
        }
        return -1;
    }

    void tick(float) {
        if (m_inFlight || std::chrono::steady_clock::now() < m_next) return;

        // Every 6th request checks for newly rated levels
        bool awarded = m_requests++ % 30 == 0;
        int category = awarded ? -1 : nextCategory();
        if (!awarded && category < 0) return;
        int page = awarded ? 0 : progress[category].page;

        // GD's servers want a form-encoded POST body and an empty user agent
        std::string body = fmt::format(
            "secret={}&gameVersion=22&binaryVersion=45&type={}&str=&star=1&page={}",
            GD_SECRET, awarded ? 11 : 4, page);
        if (!awarded) {
            body += fmt::format("&diff={}", CATEGORIES[category].diff);
            if (CATEGORIES[category].demonFilter > 0) {
                body += fmt::format("&demonFilter={}", CATEGORIES[category].demonFilter);
            }
        }

        m_inFlight = true;
        status = awarded ? "Checking newly rated levels"
            : fmt::format("Scanning {} (page {})", CATEGORIES[category].name, page + 1);

        auto request = web::WebRequest()
            .userAgent("")
            .header("Content-Type", "application/x-www-form-urlencoded")
            .bodyString(body);

        async::spawn(request.post(GD_URL), [this, category, page](web::WebResponse response) {
            onResponse(response, category, page);
        });
    }

    void onResponse(web::WebResponse& response, int category, int page) {
        m_inFlight = false;
        auto now = std::chrono::steady_clock::now();
        m_next = now + std::chrono::seconds(m_delay);

        auto result = response.string();
        std::string body = result ? result.unwrap() : "";

        // Rate limited: stop for an hour, then carry on at half the speed.
        // The game shares this limit, so pushing on could lock you out.
        if (response.code() == 429 || body.starts_with("error code: 1015")) {
            m_delay = std::min(m_delay * 2, MAX_DELAY);
            Mod::get()->setSavedValue<int>("v2-delay", m_delay);
            m_next = now + std::chrono::hours(1);
            status = "Rate limited, paused for 1 hour";
            log::warn("LevelDex: {}", status);
            return;
        }

        if (!response.ok() || body.empty() || body.starts_with("error")) {
            status = fmt::format("Server refused (HTTP {}), waiting", response.code());
            log::warn("LevelDex: {}", status);
            m_next = now + std::chrono::seconds(60);
            return;
        }
        if (body == "-1") {
            if (category >= 0 && page > 0) {
                progress[category].done = true;
                saveProgress(category);
            } else {
                status = "Server returned no levels, retrying";
                m_next = now + std::chrono::seconds(30);
            }
            return;
        }

        auto sections = split(body, "#");
        if (sections.size() < 4) return;

        std::unordered_map<std::string, std::string> creators, songs;
        for (auto const& raw : split(sections[1], "|")) {
            auto p = split(raw, ":");
            if (p.size() >= 2) creators[p[0]] = p[1];
        }
        for (auto const& raw : split(sections[2], "~:~")) {
            auto s = parseFields(raw, "~|~");
            if (!s["1"].empty()) songs[s["1"]] = s["2"] + " by " + s["4"];
        }

        auto rawLevels = split(sections[0], "|");
        std::vector<std::string> found;
        std::ofstream file((Mod::get()->getSaveDir() / "levels-v2.tsv").string(), std::ios::app);

        for (auto const& raw : rawLevels) {
            auto f = parseFields(raw, ":");
            Level l;
            l.id = f["1"];
            l.stars = toInt(f["18"]);
            l.category = category >= 0 ? category : categoryOf(f);
            if (l.id.empty() || l.stars <= 0 || l.category < 0) continue;

            l.name = safeText(f["2"]);
            auto creator = creators.find(f["6"]);
            l.creator = creator != creators.end() ? safeText(creator->second) : "Unknown";
            auto song = songs.find(f["35"]);
            if (toInt(f["35"]) == 0) l.song = fmt::format("Official song {}", toInt(f["12"]) + 1);
            else if (song != songs.end()) l.song = safeText(song->second);
            else l.song = "Song ID " + f["35"];
            l.coins = toInt(f["37"]);
            l.verifiedCoins = toInt(f["38"]);
            l.downloads = toInt(f["10"]);
            l.likes = toInt(f["14"]);
            l.length = toInt(f["15"]);
            l.objects = toInt(f["45"]);
            l.featured = toInt(f["19"]);
            l.epic = toInt(f["42"]);

            auto old = levels.find(l.id);
            if (old == levels.end() || serialize(old->second) != serialize(l)) {
                file << serialize(l) << '\n';
                levels[l.id] = l;
            }
            checkGameSave(l.id);
            found.push_back(l.id);
        }

        if (category < 0) {
            newest = found;
            return;
        }

        auto info = split(sections[3], ":");
        auto& p = progress[category];
        p.total = toInt(info[0], p.total);
        // 9999 is the server's cap, not a real total
        bool knownTotal = p.total > 0 && p.total < 9999;
        if (rawLevels.size() < 10 || (knownTotal && (page + 1) * 10 >= p.total)) p.done = true;
        else p.page = page + 1;
        saveProgress(category);
    }
};

void addLabel(CCNode* parent, std::string const& text, CCPoint pos, float scale,
              float maxWidth, float anchorX = 0.f, char const* font = "bigFont.fnt") {
    auto label = CCLabelBMFont::create(text.c_str(), font);
    label->setAnchorPoint({anchorX, .5f});
    label->limitLabelWidth(maxWidth, scale, .1f);
    label->setPosition(pos);
    parent->addChild(label);
}

void addBar(CCNode* parent, CCPoint pos, float width, float ratio, ccColor4B color) {
    constexpr float height = 9.f;
    auto back = CCLayerColor::create({0, 0, 0, 150}, width, height);
    back->setPosition({pos.x, pos.y - height / 2});
    parent->addChild(back);
    float fill = (width - 2.f) * std::clamp(ratio, 0.f, 1.f);
    if (fill <= 0.f) return;
    auto front = CCLayerColor::create(color, fill, height - 2.f);
    front->setPosition({pos.x + 1.f, pos.y - height / 2 + 1.f});
    parent->addChild(front);
}

void addButton(CCMenu* menu, char const* text, CCPoint pos, float scale,
               std::function<void()> action) {
    auto sprite = ButtonSprite::create(text);
    sprite->setScale(scale);
    auto button = CCMenuItemExt::createSpriteExtra(sprite, [action](auto) { action(); });
    button->setPosition(pos);
    menu->addChild(button);
}

void showDetails(Level const& l) {
    static constexpr char const* LENGTHS[] = {"Tiny", "Short", "Medium", "Long", "XL", "Platformer"};
    static constexpr char const* RATINGS[] = {"Epic", "Legendary", "Mythic"};
    std::string rating = l.epic >= 1 && l.epic <= 3 ? RATINGS[l.epic - 1]
        : l.featured > 0 ? "Featured" : "Star rated";

    auto text = fmt::format(
        "<cy>{}</c> by <cg>{}</c>\n"
        "{} | {} {} | {}\n"
        "Coins: {} ({})\n"
        "Downloads: {} | Likes: {}\n"
        "Length: {} | Objects: {}\n"
        "Song: {}\n"
        "ID: {} | {}",
        l.name, l.creator,
        CATEGORIES[l.category].name, l.stars, l.length == 5 ? "moons" : "stars", rating,
        l.coins, l.verifiedCoins ? "verified" : "unverified",
        l.downloads, l.likes,
        LENGTHS[std::clamp(l.length, 0, 5)],
        l.objects > 0 ? std::to_string(l.objects) : "unknown",
        l.song,
        l.id, LevelDex::get().completed.count(l.id) ? "<cg>Completed</c>" : "Not completed");

    createQuickPopup("Level Info", text, "Close", "Copy ID", [id = l.id](auto, bool copy) {
        if (copy) geode::utils::clipboard::write(id);
    });
}

// category -1 shows the newest rated levels
class LevelListPopup : public Popup {
public:
    static LevelListPopup* create(int category) {
        auto ret = new LevelListPopup();
        if (ret->init(category)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

private:
    std::vector<std::string> m_ids;
    CCNode* m_rows = nullptr;
    int m_page = 0;

    bool init(int category) {
        if (!Popup::init(380.f, 280.f)) return false;
        setTitle(category < 0 ? "Newest Rated" : CATEGORIES[category].name);

        auto& data = LevelDex::get();
        if (category < 0) {
            m_ids = data.newest;
        } else {
            for (auto const& [id, l] : data.levels) {
                if (l.category == category) m_ids.push_back(id);
            }
            std::sort(m_ids.begin(), m_ids.end(), [](auto const& a, auto const& b) {
                return toInt(a) > toInt(b);
            });
        }

        m_rows = CCNode::create();
        m_mainLayer->addChild(m_rows);
        build();
        return true;
    }

    void build() {
        m_rows->removeAllChildren();
        auto& data = LevelDex::get();
        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        m_rows->addChild(menu);

        constexpr int PER_PAGE = 7;
        int pages = std::max(1, (static_cast<int>(m_ids.size()) + PER_PAGE - 1) / PER_PAGE);
        m_page = (m_page + pages) % pages;

        if (m_ids.empty()) addLabel(m_rows, "Nothing scanned yet", {190.f, 140.f}, .5f, 340.f, .5f);

        for (int row = 0; row < PER_PAGE; ++row) {
            size_t i = m_page * PER_PAGE + row;
            if (i >= m_ids.size()) break;
            auto level = data.levels.at(m_ids[i]);
            float y = 228.f - row * 27.f;
            addLabel(m_rows, level.name, {18.f, y + 5.f}, .45f, 270.f);
            addLabel(m_rows, fmt::format("by {}  |  {}*{}", level.creator, level.stars,
                data.completed.count(level.id) ? "  |  DONE" : ""),
                {18.f, y - 7.f}, .5f, 270.f, 0.f, "goldFont.fnt");
            addButton(menu, "Info", {345.f, y}, .55f, [level] { showDetails(level); });
        }

        addButton(menu, "<", {110.f, 24.f}, .6f, [this] { --m_page; build(); });
        addButton(menu, ">", {270.f, 24.f}, .6f, [this] { ++m_page; build(); });
        addLabel(m_rows, fmt::format("{}/{}", m_page + 1, pages), {190.f, 24.f}, .4f, 100.f, .5f);
    }
};

class DashboardPopup : public Popup {
public:
    static DashboardPopup* create() {
        auto ret = new DashboardPopup();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

private:
    CCNode* m_stats = nullptr;

    bool init() {
        if (!Popup::init(440.f, 290.f)) return false;
        LevelDex::get().importCompletions();
        setTitle("LevelDex");

        m_stats = CCNode::create();
        m_mainLayer->addChild(m_stats);

        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        m_mainLayer->addChild(menu);

        for (int i = 0; i < CATEGORY_COUNT; ++i) {
            addButton(menu, "View", {414.f, 218.f - i * 17.f}, .4f, [i] {
                LevelListPopup::create(i)->show();
            });
        }
        addButton(menu, "Newest Rated", {220.f, 20.f}, .6f, [] {
            LevelListPopup::create(-1)->show();
        });

        refresh(0.f);
        schedule(schedule_selector(DashboardPopup::refresh), 2.f);
        return true;
    }

    // Redraws bars and numbers while the scan runs
    void refresh(float) {
        m_stats->removeAllChildren();
        auto& data = LevelDex::get();

        std::array<int, CATEGORY_COUNT> found{}, done{};
        for (auto const& [id, l] : data.levels) {
            ++found[l.category];
            if (data.completed.count(id)) ++done[l.category];
        }

        addLabel(m_stats, fmt::format("{} rated levels  |  {}", data.levels.size(), data.status),
            {220.f, 252.f}, .5f, 400.f, .5f, "goldFont.fnt");
        addLabel(m_stats, "SCANNED", {100.f, 236.f}, .3f, 100.f);
        addLabel(m_stats, "COMPLETED", {255.f, 236.f}, .3f, 100.f);

        for (int i = 0; i < CATEGORY_COUNT; ++i) {
            auto const& p = data.progress[i];
            float y = 218.f - i * 17.f;
            bool known = p.total > 0 && p.total < 9999;
            float scanned = p.done ? 1.f : known ? std::min(.99f, p.page * 10.f / p.total) : 0.f;

            addLabel(m_stats, CATEGORIES[i].name, {14.f, y}, .35f, 80.f);
            addBar(m_stats, {100.f, y}, 90.f, scanned, {80, 190, 255, 255});
            addLabel(m_stats, p.done || known ? fmt::format("{}%", static_cast<int>(scanned * 100))
                : fmt::format("pg {}", p.page), {195.f, y}, .3f, 52.f);

            float ratio = found[i] ? static_cast<float>(done[i]) / found[i] : 0.f;
            addBar(m_stats, {255.f, y}, 80.f, ratio, {90, 230, 90, 255});
            addLabel(m_stats, fmt::format("{}/{}", done[i], found[i]), {340.f, y}, .3f, 52.f);
        }
    }
};
}

class $modify(LevelDexMenu, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        LevelDex::get().start();

        auto menu = this->getChildByID("bottom-menu");
        if (!menu) return true;

        auto sprite = CCSprite::createWithSpriteFrameName("GJ_levelSearchBtn_001.png");
        if (!sprite) sprite = CCSprite::createWithSpriteFrameName("GJ_searchBtn_001.png");
        if (!sprite) return true;

        auto button = CCMenuItemSpriteExtra::create(
            sprite, this, menu_selector(LevelDexMenu::onLevelDex));
        button->setID("leveldex-button"_spr);
        menu->addChild(button);
        menu->updateLayout();
        return true;
    }

    void onLevelDex(CCObject*) {
        DashboardPopup::create()->show();
    }
};

class $modify(LevelDexPlayLayer, PlayLayer) {
    void levelComplete() {
        PlayLayer::levelComplete();
        // Practice and start-position runs don't count
        if (m_level && !m_isPracticeMode && !m_isTestMode) {
            LevelDex::get().recordCompletion(m_level->m_levelID.value());
        }
    }
};
