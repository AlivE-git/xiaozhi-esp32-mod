#include "mcp_tools.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <nvs.h>
#include <sdkconfig.h>

#include <algorithm>
#include <iterator>

#include "application.h"
#include "board.h"
#include "display.h"
#include "features/currency/currency_converter.h"
#include "features/joke/joke_reader.h"
#include "features/reminder/reminder_store.h"
#include "features/radio/esp32_radio.h"
#include "features/rss/rss_reader.h"
#include "features/timer/countdown_timer.h"
#include "features/websearch/web_search.h"
#include "features/wol/wol.h"
#include "lvgl_image.h"
#include "lvgl_theme.h"
#include "mcp_server.h"
#include "settings.h"
#include "web_search_format.h"

#define TAG "MCP"

namespace {

constexpr char kTavilyToolName[] = "self.tavily.web_search";
constexpr char kTavilyApiKeyNvsKey[] = "tavily_api_key";

bool IsValidTavilyApiKey(std::string_view key) {
    return key.size() <= McpTools::kTavilyApiKeyMaxLength &&
           std::all_of(key.begin(), key.end(), [](unsigned char c) { return c > ' ' && c < 0x7f; });
}

std::string LoadTavilyApiKey() {
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) != ESP_OK) {
        return {};
    }
    char key[McpTools::kTavilyApiKeyMaxLength + 1] = {};
    std::size_t size = sizeof(key);
    auto error = nvs_get_str(nvs, kTavilyApiKeyNvsKey, key, &size);
    nvs_close(nvs);
    return error == ESP_OK && IsValidTavilyApiKey(key) ? key : "";
}

// One web search tool for both builds; the build decides whether the request
// goes to Tavily directly or through the Apps Script proxy.
ToolResult SearchTavily(const PropertyList& properties) {
    auto query = properties["query"].value<std::string>();
    if (query.find_first_not_of(" \t\r\n") == std::string::npos) {
        return std::unexpected("Enter a search query");
    }
#if CONFIG_WEB_SEARCH_APPS_SCRIPT
    // Tavily answers 403 from some regions, so the answer comes from the Apps
    // Script proxy configured in the System tab of the device page.
    return websearch::Ask(query, false);
#else
    auto key = LoadTavilyApiKey();
    if (key.empty()) {
        return std::unexpected(
            "Веб-поиск не настроен: сохраните API-ключ Tavily в веб-интерфейсе устройства, "
            "вкладка «Система»");
    }

    CJsonUniquePtr request(cJSON_CreateObject());
    if (!request || !cJSON_AddStringToObject(request.get(), "query", query.c_str()) ||
        !cJSON_AddNumberToObject(request.get(), "max_results", 3) ||
        !cJSON_AddBoolToObject(request.get(), "include_answer", true)) {
        return std::unexpected("Could not create Tavily request");
    }
    CJsonStringUniquePtr body(cJSON_PrintUnformatted(request.get()));
    if (!body) {
        return std::unexpected("Could not encode Tavily request");
    }

    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(4) : nullptr;
    if (!http) {
        return std::unexpected("Network unavailable");
    }
    http->SetTimeout(8000);
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Authorization", "Bearer " + key);
    http->SetContent(std::string(body.get()));
    if (auto opened = http->Open("POST", "https://api.tavily.com/search"); !opened) {
        return std::unexpected("Could not connect to Tavily: " + opened.error().ToString());
    }

    auto status = http->GetStatusCode();
    if (!status) {
        return std::unexpected("Could not read Tavily status: " + status.error().ToString());
    }
    if (*status != 200) {
        return std::unexpected("Tavily returned HTTP " + std::to_string(*status));
    }
    auto response = ReadBounded(*http, kMaxWebSearchResponseBytes);
    http->Close();
    if (!response) {
        return std::unexpected(std::move(response.error()));
    }
    auto result = FormatWebSearchResults(*response, query);
    if (!result) {
        return std::unexpected(std::move(result.error()));
    }
    return std::move(*result);
#endif  // CONFIG_WEB_SEARCH_APPS_SCRIPT
}

// Registered in both builds whether or not it is configured yet, so the Web UI
// "Навыки" list always shows it and it can be marked read-only in advance; until
// the settings are filled in it answers with a hint about what to set up.
void RegisterTavilyTool(McpServer& server) {
    // The tool keeps the upstream name in both builds, so the tool list and the
    // documentation stay identical; only the backend differs.
#if CONFIG_WEB_SEARCH_APPS_SCRIPT
    constexpr char kDescription[] =
        "Search the internet and read the answer to the user. Use it for facts, definitions, "
        "explanations and any question that needs current or outside information. `query` is "
        "the question itself, rephrased as a search query in the user's language. Read the "
        "returned text to the user as it is; if it says the search is not set up, tell the "
        "user to fill in the deployment id and token in the System tab of the device web page.";
#else
    constexpr char kDescription[] =
        "Search the web from this device using the configured Tavily account. "
        "Provide a concise search query. Returns an answer and source URLs with snippets. "
        "If it says the key is not set, tell the user to save a Tavily API key in the "
        "System tab of the device web page.";
#endif
    server.AddTool(kTavilyToolName, kDescription,
                   PropertyList({Property("query", kPropertyTypeString).SetMaxLength(400)}),
                   SearchTavily);
}

}  // namespace

bool McpTools::HasTavilyApiKey() { return !LoadTavilyApiKey().empty(); }

esp_err_t McpTools::SaveTavilyApiKey(const std::string& key) {
    if (!IsValidTavilyApiKey(key)) {
        return ESP_ERR_INVALID_ARG;
    }
    const bool configured = !key.empty();
    nvs_handle_t nvs;
    auto result = nvs_open("wifi", NVS_READWRITE, &nvs);
    if (result != ESP_OK) {
        return result;
    }
    if (configured) {
        result = nvs_set_str(nvs, kTavilyApiKeyNvsKey, key.c_str());
    } else {
        result = nvs_erase_key(nvs, kTavilyApiKeyNvsKey);
        if (result == ESP_ERR_NVS_NOT_FOUND) {
            result = ESP_OK;
        }
    }
    if (result == ESP_OK) {
        result = nvs_commit(nvs);
    }
    nvs_close(nvs);
    // The tool itself stays registered; an empty key only makes it answer with a
    // setup hint, so this does not have to touch the tool list.
    return result;
}

void McpServer::AddCommonTools() {
    // *Important* To speed up the response time, we add the common tools to the beginning of
    // the tools list to utilize the prompt cache.
    // **重要** 为了提升响应速度，我们把常用的工具放在前面，利用 prompt cache 的特性。

    // Backup the original tools list and restore it after adding the common tools.
    decltype(tools_) original_tools;
    {
        std::lock_guard lock(tools_mutex_);
        original_tools.swap(tools_);
    }
    auto& board = Board::GetInstance();

    // Do not add custom tools here.
    // Custom tools must be added in the board's InitializeTools function.

    AddTool("self.get_device_status",
            "Provides the real-time information of the device, including the current status of the "
            "audio speaker, screen, battery, network, and why the device last restarted.\n"
            "Use this tool for: \n"
            "1. Answering questions about current condition (e.g. what is the current volume of "
            "the audio speaker?)\n"
            "2. Answering why the device rebooted or restarted - whether it was powered on, "
            "reset by its button, or crashed. This is about the device, not about the "
            "conversation.\n"
            "3. As the first step to control the device (e.g. turn up / down the volume of the "
            "audio speaker, etc.)",
            PropertyList(), [&board](const PropertyList& properties) -> ReturnValue {
                return board.GetDeviceStatusJson();
            });

    AddTool("self.audio_speaker.set_volume",
            "Set the volume of the audio speaker. If the current volume is unknown, you must call "
            "`self.get_device_status` tool first and then call this tool.",
            PropertyList({Property("volume", kPropertyTypeInteger, 0, 100)}),
            [&board](const PropertyList& properties) -> ReturnValue {
                auto codec = board.GetAudioCodec();
                codec->SetOutputVolume(properties["volume"].value<int>());
                return true;
            });

    // Shared by the getter and the setter below: both answer with the band layout
    // and the gains that are in effect after the call.
    auto eq_json = [](const std::vector<int>& gains) {
        std::string out = "{\"bands_hz\":[";
        for (int i = 0; i < AudioCodec::eq_band_count(); ++i) {
            if (i > 0) {
                out += ',';
            }
            out += std::to_string(AudioCodec::eq_band_freq(i));
        }
        out += "],\"gains_db\":[";
        for (int i = 0; i < AudioCodec::eq_band_count(); ++i) {
            if (i > 0) {
                out += ',';
            }
            out += std::to_string(i < static_cast<int>(gains.size()) ? gains[i] : 0);
        }
        out += "]}";
        return out;
    };

    AddTool("self.audio_speaker.get_eq",
            "Get the current 8-band audio equalizer settings. Bands: 60, 125, 250, 500, 1000, "
            "2000, 4000, 8000 Hz. Returns gains in dB for each band.",
            PropertyList(), [&board, eq_json](const PropertyList& properties) -> ReturnValue {
                auto codec = board.GetAudioCodec();
                return eq_json(codec->GetEqGains());
            });

    AddTool("self.audio_speaker.set_eq",
            "Set the 8-band audio equalizer. Provide gain in dB for each band (range -15..15): "
            "gain_60, gain_125, gain_250, gain_500, gain_1000, gain_2000, gain_4000, gain_8000. "
            "Use 0 for a flat response. Call self.audio_speaker.get_eq first if you need current "
            "values.",
            PropertyList({Property("gain_60", kPropertyTypeInteger, -15, 15),
                          Property("gain_125", kPropertyTypeInteger, -15, 15),
                          Property("gain_250", kPropertyTypeInteger, -15, 15),
                          Property("gain_500", kPropertyTypeInteger, -15, 15),
                          Property("gain_1000", kPropertyTypeInteger, -15, 15),
                          Property("gain_2000", kPropertyTypeInteger, -15, 15),
                          Property("gain_4000", kPropertyTypeInteger, -15, 15),
                          Property("gain_8000", kPropertyTypeInteger, -15, 15)}),
            [&board, eq_json](const PropertyList& properties) -> ReturnValue {
                auto codec = board.GetAudioCodec();
                std::vector<int> gains = {properties["gain_60"].value<int>(),
                                          properties["gain_125"].value<int>(),
                                          properties["gain_250"].value<int>(),
                                          properties["gain_500"].value<int>(),
                                          properties["gain_1000"].value<int>(),
                                          properties["gain_2000"].value<int>(),
                                          properties["gain_4000"].value<int>(),
                                          properties["gain_8000"].value<int>()};
                codec->SetEqGains(gains);
                return eq_json(codec->GetEqGains());
            });

    auto backlight = board.GetBacklight();
    if (backlight) {
        AddTool("self.screen.set_brightness", "Set the brightness of the screen.",
                PropertyList({Property("brightness", kPropertyTypeInteger, 0, 100)}),
                [backlight](const PropertyList& properties) -> ReturnValue {
                    uint8_t brightness =
                        static_cast<uint8_t>(properties["brightness"].value<int>());
                    backlight->SetBrightness(brightness, true);
                    return true;
                });
    }

#ifdef HAVE_LVGL
    auto display = board.GetDisplay();
    if (display && display->GetTheme() != nullptr) {
        AddTool("self.screen.set_theme",
                "Set the theme of the screen. The theme can be `light` or `dark`.",
                PropertyList({Property("theme", kPropertyTypeString)}),
                [display](const PropertyList& properties) -> ReturnValue {
                    auto theme_name = properties["theme"].value<std::string>();
                    auto& theme_manager = LvglThemeManager::GetInstance();
                    auto theme = theme_manager.GetTheme(theme_name);
                    if (theme != nullptr) {
                        display->SetTheme(theme);
                        return true;
                    }
                    return false;
                });
    }

    auto camera = board.GetCamera();
    if (camera) {
        AddTool("self.camera.take_photo",
                "Always remember you have a camera. If the user asks you to see something, use "
                "this tool to take a photo and then explain it.\n"
                "Args:\n"
                "  `question`: The question that you want to ask about the photo.\n"
                "Return:\n"
                "  A JSON object that provides the photo information.",
                PropertyList({Property("question", kPropertyTypeString)}),
                [](const PropertyList& properties, const McpRequestContext& context) -> ToolResult {
                    auto camera = Board::GetInstance().GetCamera();
                    if (camera == nullptr) {
                        return std::unexpected("Camera unavailable");
                    }
                    // Lower the priority to do the camera capture
                    TaskPriorityReset priority_reset(1);

                    if (!camera->Capture()) {
                        return std::unexpected("Failed to capture photo");
                    }
                    auto question = properties["question"].value<std::string>();
                    auto result = context.vision ? camera->Explain(question, context.vision->url,
                                                                   context.vision->token)
                                                 : camera->Explain(question);
                    if (!result) {
                        return std::unexpected(std::move(result.error()));
                    }
                    return std::move(*result);
                });
    }
#endif

    // Internet radio control
    auto radio = Application::GetInstance().GetRadio();
    if (radio) {
        AddTool("self.radio.play_station",
                "Play a radio station by name or genre. Names and keywords are matched "
                "case-insensitively (partial match also works); a genre such as «джаз» plays a "
                "random station of that genre. Pass an empty `station_name` to play a random "
                "station. Use self.radio.list_stations to list all stations.",
                PropertyList({Property("station_name", kPropertyTypeString)}),
                [radio](const PropertyList& properties) -> ReturnValue {
                    auto station_name = properties["station_name"].value<std::string>();
                    if (radio->PlayStation(station_name)) {
                        const std::string played = radio->GetCurrentStation();
                        return "Playing radio station: " + (played.empty() ? station_name : played);
                    }
                    return std::string(
                        "Ошибка: станция не найдена. Используйте self.radio.list_stations для "
                        "списка станций.");
                });
        AddTool("self.radio.play_url",
                "Play a custom radio stream by direct URL (http/https mp3 or aac stream).",
                PropertyList({Property("url", kPropertyTypeString)}),
                [radio](const PropertyList& properties) -> ReturnValue {
                    auto url = properties["url"].value<std::string>();
                    if (radio->PlayUrl(url, "")) {
                        return "Playing radio url: " + url;
                    }
                    return std::string("Ошибка: не удалось начать воспроизведение URL");
                });
        AddTool("self.radio.stop", "Stop the currently playing radio stream.", PropertyList(),
                [radio](const PropertyList& properties) -> ReturnValue {
                    radio->Stop();
                    return std::string("Stopping radio");
                });
        AddTool("self.radio.list_stations",
                "List all available radio stations by name, with their keywords in brackets.",
                PropertyList(), [radio](const PropertyList& properties) -> ReturnValue {
                    std::string response = "Available radio stations:\n";
                    for (const auto& s : radio->GetStationList()) {
                        response += "- " + s + "\n";
                    }
                    return response;
                });
    }

    // Countdown timer control
    auto timer = Application::GetInstance().GetTimer();
    if (timer) {
        AddTool("self.timer.set",
                "Set a countdown timer. Convert the requested time into seconds: 1 minute = 60, "
                "5 minutes = 300, 1 hour = 3600. The remaining time is shown on the device "
                "display and the device rings when the timer ends. Use self.timer.stop to cancel "
                "it and self.timer.get_remaining to check how much time is left.",
                PropertyList({Property("duration_seconds", kPropertyTypeInteger, 1, 86400)}),
                [timer](const PropertyList& properties) -> ReturnValue {
                    int seconds = properties["duration_seconds"].value<int>();
                    if (!timer->Start(seconds)) {
                        return std::string("Ошибка: не удалось установить таймер");
                    }
                    return "Таймер установлен на " + timer->FormatRemaining();
                });
        AddTool("self.timer.stop", "Stop and cancel the running countdown timer.", PropertyList(),
                [timer](const PropertyList& properties) -> ReturnValue {
                    if (timer->Stop()) {
                        return std::string("Таймер остановлен");
                    }
                    return std::string("Активного таймера нет");
                });
        AddTool("self.timer.get_remaining",
                "Get how much time is left on the countdown timer. Returns the remaining time "
                "as MM:SS plus the number of seconds.",
                PropertyList(), [timer](const PropertyList& properties) -> ReturnValue {
                    if (!timer->IsRunning()) {
                        return std::string("Активного таймера нет");
                    }
                    return "Осталось " + timer->FormatRemaining() + " (" +
                           std::to_string(timer->GetRemainingSeconds()) + " секунд)";
                });
    }

    // RSS news reader
    auto rss = Application::GetInstance().GetRssReader();
    if (rss) {
        AddTool("self.rss.list_feeds",
                "List the RSS news feeds configured on the device. Use it when the user asks "
                "which news sources are available.",
                PropertyList(), [rss](const PropertyList& properties) -> ReturnValue {
                    auto feeds = rss->GetFeeds();
                    if (feeds.empty()) {
                        return std::string(
                            "RSS-ленты не настроены. Их можно добавить в веб-интерфейсе устройства.");
                    }
                    std::string response = "RSS-ленты устройства:\n";
                    for (const auto& [key, feed] : feeds) {
                        response += "- " + feed.name;
                        if (!feed.category.empty()) {
                            response += " [" + feed.category + "]";
                        }
                        if (!feed.aliases.empty()) {
                            response += " (" + feed.aliases.front() + ")";
                        }
                        response += ": " + feed.url + "\n";
                    }
                    return response;
                });
        AddTool("self.rss.read_latest",
                "Read the latest news headlines from one RSS feed aloud. Fetches the feed from "
                "the internet right now, so relay the returned headlines to the user. `feed` is "
                "required: the feed name, alias or category as spoken by the user; a category "
                "with several feeds reads a random one of them. There is no default feed, so "
                "when the user did not name one, call self.rss.list_feeds first and ask which "
                "feed to read. `count` is how many headlines to read (1-10).",
                PropertyList({Property("feed", kPropertyTypeString),
                              Property("count", kPropertyTypeInteger, 5, 1, 10)}),
                [rss](const PropertyList& properties) -> ReturnValue {
                    auto feed = properties["feed"].value<std::string>();
                    int count = properties["count"].value<int>();
                    return rss->ReadHeadlines(feed, count);
                });
    }

    // Reminders kept on the device, independent of the network.
    AddTool("self.reminder.add",
            "Set a reminder on the device itself: at that moment the device plays a sound "
            "and shows `text` on the screen. Use it whenever the user says \"напомни\" with "
            "their own wording, e.g. \"напомни через 10 минут выключить машинку\" or "
            "\"напомни в 22:40 позвонить маме\". `text` is the short action to remind about, "
            "in the user's words and without the time. Pass `minutes` when the user speaks "
            "in a delay (\"через 10 минут\", \"через полтора часа\" = 90) and `at` as "
            "\"HH:MM\" when they name a clock time. Pass `date` when the user names another "
            "day: \"today\", \"tomorrow\", \"послезавтра\", \"13.11\" or \"2026-11-13\"; "
            "with a date but no time the reminder is set for 09:00. Pass `minutes` alone, or "
            "`date` and `at` together. This does not create a Google Calendar event, so "
            "confirm the wording and the time to the user instead of asking for anything "
            "else.",
            PropertyList({Property("text", kPropertyTypeString),
                          Property("minutes", kPropertyTypeInteger, 0, 0, 10080),
                          Property("at", kPropertyTypeString, std::string("")),
                          Property("date", kPropertyTypeString, std::string(""))}),
            [](const PropertyList& properties) -> ReturnValue {
                const std::string text = properties["text"].value<std::string>();
                const std::string at = properties["at"].value<std::string>();
                const std::string date = properties["date"].value<std::string>();
                const int minutes = properties["minutes"].value<int>();
                reminder::Item added;
                std::string error;
                if (!at.empty() || !date.empty()) {
                    if (!reminder::AddAt(date, at, text, added, error)) {
                        return std::string("Ошибка: ") + error + ".";
                    }
                } else if (!reminder::AddIn(minutes > 0 ? minutes : 10, text, added,
                                            error)) {
                    return std::string("Ошибка: ") + error + ".";
                }
                return reminder::DescribeItem(added);
            });

    AddTool("self.reminder.list",
            "Read the reminders that are still waiting on the device to the user, soonest "
            "first. Use it when the user asks what they asked to be reminded about or asks "
            "to read the reminder list aloud; the returned text is meant to be spoken.",
            PropertyList({Property("max_items", kPropertyTypeInteger, 5, 1, 10)}),
            [](const PropertyList& properties) -> ReturnValue {
                return reminder::Describe(properties["max_items"].value<int>());
            });

    AddTool("self.reminder.remove",
            "Cancel reminders stored on the device. Use it when the user says \"отмени "
            "напоминание\", \"убери напоминание про машину\" or \"убери все напоминания\". "
            "Pass `match` with the words the user used to name the reminder; only the first "
            "matching reminder is cancelled, so repeat which one was removed. Set `all` to "
            "true only when the user clearly wants every reminder gone.",
            PropertyList({Property("match", kPropertyTypeString, std::string("")),
                          Property("all", kPropertyTypeBoolean, false)}),
            [](const PropertyList& properties) -> ReturnValue {
                if (properties["all"].value<bool>()) {
                    const int count = reminder::RemoveAll();
                    if (count == 0) {
                        return std::string("Напоминаний не было.");
                    }
                    return "Убрал все напоминания: " + std::to_string(count) + ".";
                }
                const std::string match = properties["match"].value<std::string>();
                reminder::Item removed;
                std::string error;
                if (!reminder::RemoveMatching(match, removed, error)) {
                    return std::string("Ошибка: ") + error + ".";
                }
                return "Убрал напоминание: " + reminder::WhenText(removed.due) + " — " +
                       removed.text + ".";
            });

    // Random joke reader
    AddTool("self.joke.tell",
            "Tell a random Russian joke aloud. Fetches a fresh joke from the internet right "
            "now, so read the returned text to the user as it is. Call it again when the user "
            "asks for another joke.",
            PropertyList(), [](const PropertyList& properties) -> ReturnValue {
                return JokeReader::Tell();
            });

    // Currency converter
    AddTool("self.currency.convert",
            "Convert money between currencies using current daily exchange rates. Use it for "
            "exchange-rate questions and conversions, e.g. \"курс доллара\", \"курс евро к "
            "тенге\" or \"100 тенге в рублях\". Pass ISO 4217 codes: рубль=RUB, доллар=USD, "
            "тенге=KZT, евро=EUR, юань=CNY. For a plain rate question keep `amount` at 1; `to` "
            "defaults to RUB, so pass it explicitly for any other target currency. Read the "
            "returned text to the user.",
            PropertyList({Property("from", kPropertyTypeString),
                          Property("to", kPropertyTypeString, std::string("RUB")),
                          Property("amount", kPropertyTypeInteger, 1, 1, 1000000000)}),
            [](const PropertyList& properties) -> ReturnValue {
                CurrencyConverter::Rate rate;
                std::string error;
                if (!CurrencyConverter::Convert(properties["from"].value<std::string>(),
                                                properties["to"].value<std::string>(),
                                                properties["amount"].value<int>(), rate, error)) {
                    return std::string("Ошибка: ") + error;
                }
                return CurrencyConverter::Describe(rate);
            });

    // Wake-on-LAN: the computer is off, so only its saved MAC address is needed.
    PropertyList wake_properties;
    wake_properties.AddProperty(Property("name", kPropertyTypeString, std::string("")));
    AddTool("self.pc.wake",
            "Turn on a computer in the local network with Wake-on-LAN. Use it when the user "
            "asks to turn on, wake up or start a computer. The computers are configured in the "
            "Web UI; pass the name of the one the user asked for in `name`, or leave `name` "
            "empty when the user did not name one: that wakes the computer marked as default.",
            wake_properties, [](const PropertyList& properties) -> ReturnValue {
                wol::Computer computer;
                std::string error;
                if (!wol::Wake(properties["name"].value<std::string>(), computer, error)) {
                    ESP_LOGW(TAG, "Wake-on-LAN failed: %s", error.c_str());
                    return std::string("Ошибка: ") + error;
                }
                return std::string("Магический пакет отправлен, включается «") + computer.name +
                       "».";
            });

    AddTool("self.pc.list_computers",
            "List the computers saved for Wake-on-LAN with their names. Use it when the user "
            "asks which computers can be turned on or what their names are.",
            PropertyList(), [](const PropertyList& properties) -> ReturnValue {
                const std::vector<wol::Computer> computers = wol::LoadComputers();
                if (computers.empty()) {
                    return std::string(
                        "Список компьютеров пуст: добавьте компьютер в веб-интерфейсе на "
                        "вкладке Wake-on-LAN.");
                }
                std::string text = "Сохранены компьютеры: ";
                for (size_t i = 0; i < computers.size(); ++i) {
                    if (i > 0) {
                        text += ", ";
                    }
                    text += computers[i].name;
                    if (computers[i].is_default) {
                        text += " (по умолчанию)";
                    }
                }
                text += ". Назовите нужный, чтобы включить его.";
                return text;
            });

    // Web search is part of the tool list in every build; only the backend and the
    // settings location differ.
    RegisterTavilyTool(*this);

    // Restore the original tools list to the end of the tools list
    std::lock_guard lock(tools_mutex_);
    tools_.insert(tools_.end(), std::make_move_iterator(original_tools.begin()),
                  std::make_move_iterator(original_tools.end()));
}


void McpServer::AddUserOnlyTools() {
    // System tools
    AddUserOnlyTool("self.get_system_info", "Get the system information", PropertyList(),
                    [this](const PropertyList& properties) -> ReturnValue {
                        auto& board = Board::GetInstance();
                        return board.GetSystemInfoJson();
                    });

    AddUserOnlyTool("self.reboot", "Reboot the system", PropertyList(),
                    [this](const PropertyList& properties) -> ReturnValue {
                        auto& app = Application::GetInstance();
                        app.Schedule([&app]() {
                            ESP_LOGW(TAG, "User requested reboot");
                            vTaskDelay(pdMS_TO_TICKS(1000));

                            app.Reboot();
                        });
                        return true;
                    });

    // Firmware upgrade
    AddUserOnlyTool(
        "self.upgrade_firmware",
        "Upgrade firmware from a specific URL. This will download and install the firmware, then "
        "reboot the device.",
        PropertyList({Property("url", kPropertyTypeString,
                               "The URL of the firmware binary file to download and install")}),
        [this](const PropertyList& properties) -> ReturnValue {
            auto url = properties["url"].value<std::string>();
            ESP_LOGI(TAG, "User requested firmware upgrade from URL: %s", url.c_str());

            auto& app = Application::GetInstance();
            app.Schedule([url, &app]() {
                bool success = app.UpgradeFirmware(url);
                if (!success) {
                    ESP_LOGE(TAG, "Firmware upgrade failed");
                }
            });

            return true;
        });

    // Display control
#ifdef HAVE_LVGL
    auto display = Board::GetInstance().GetDisplay();
    if (display != nullptr && display->SupportsGuiOperations()) {
        AddUserOnlyTool("self.screen.get_info",
                        "Information about the screen, including width, height, etc.",
                        PropertyList(), [display](const PropertyList& properties) -> ReturnValue {
                            cJSON* json = cJSON_CreateObject();
                            cJSON_AddNumberToObject(json, "width", display->width());
                            cJSON_AddNumberToObject(json, "height", display->height());
                            cJSON_AddBoolToObject(json, "monochrome", display->IsMonochrome());
                            return json;
                        });

#if CONFIG_LV_USE_SNAPSHOT
        AddUserOnlyTool(
            "self.screen.snapshot", "Snapshot the screen and upload it to a specific URL",
            PropertyList({Property("url", kPropertyTypeString),
                          Property("quality", kPropertyTypeInteger, 80, 1, 100)}),
            [display](const PropertyList& properties) -> ToolResult {
                auto url = properties["url"].value<std::string>();
                auto quality = properties["quality"].value<int>();

                std::string jpeg_data;
                if (!display->SnapshotToJpeg(jpeg_data, quality)) {
                    return std::unexpected("Failed to snapshot screen");
                }

                ESP_LOGI(TAG, "Upload snapshot %u bytes to %s", jpeg_data.size(), url.c_str());

                // 构造multipart/form-data请求体
                std::string boundary = "----ESP32_SCREEN_SNAPSHOT_BOUNDARY";

                auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);
                http->SetHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
                if (auto opened = http->Open("POST", url); !opened) {
                    return std::unexpected("Failed to open URL: " + url + " (" +
                                           opened.error().ToString() + ")");
                }
                auto write_or_fail = [&http](const char* data,
                                             size_t size) -> std::optional<std::string> {
                    if (auto written = http->Write(data, size); !written) {
                        return written.error().ToString();
                    }
                    return std::nullopt;
                };
                {
                    // 文件字段头部
                    std::string file_header;
                    file_header += "--" + boundary + "\r\n";
                    file_header +=
                        "Content-Disposition: form-data; name=\"file\"; "
                        "filename=\"screenshot.jpg\"\r\n";
                    file_header += "Content-Type: image/jpeg\r\n";
                    file_header += "\r\n";
                    if (auto error = write_or_fail(file_header.c_str(), file_header.size());
                        error) {
                        http->Close();
                        return std::unexpected("Failed to upload screenshot: " + *error);
                    }
                }

                // JPEG数据
                if (auto error = write_or_fail((const char*)jpeg_data.data(), jpeg_data.size());
                    error) {
                    http->Close();
                    return std::unexpected("Failed to upload screenshot: " + *error);
                }

                {
                    // multipart尾部
                    std::string multipart_footer;
                    multipart_footer += "\r\n--" + boundary + "--\r\n";
                    if (auto error =
                            write_or_fail(multipart_footer.c_str(), multipart_footer.size());
                        error) {
                        http->Close();
                        return std::unexpected("Failed to upload screenshot: " + *error);
                    }
                }
                if (auto error = write_or_fail("", 0); error) {
                    http->Close();
                    return std::unexpected("Failed to upload screenshot: " + *error);
                }

                auto upload_status = http->GetStatusCode();
                if (!upload_status) {
                    return std::unexpected(upload_status.error().ToString());
                }
                if (*upload_status != 200) {
                    return std::unexpected("Unexpected status code: " +
                                           std::to_string(*upload_status));
                }
                std::string result = http->ReadAll();
                http->Close();
                ESP_LOGI(TAG, "Snapshot screen result: %s", result.c_str());
                return true;
            });

        AddUserOnlyTool(
            "self.screen.preview_image", "Preview an image on the screen",
            PropertyList({Property("url", kPropertyTypeString)}),
            [display](const PropertyList& properties) -> ToolResult {
                auto url = properties["url"].value<std::string>();
                auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);

                if (auto opened = http->Open("GET", url); !opened) {
                    return std::unexpected("Failed to open URL: " + url + " (" +
                                           opened.error().ToString() + ")");
                }
                auto status_code = http->GetStatusCode();
                if (!status_code) {
                    return std::unexpected(status_code.error().ToString());
                }
                if (*status_code != 200) {
                    return std::unexpected("Unexpected status code: " +
                                           std::to_string(*status_code));
                }

                size_t content_length = http->GetBodyLength();
                using BufferPtr = std::unique_ptr<char, decltype(&heap_caps_free)>;
                BufferPtr data(
                    static_cast<char*>(heap_caps_malloc(content_length, MALLOC_CAP_8BIT)),
                    heap_caps_free);
                if (data == nullptr) {
                    return std::unexpected("Failed to allocate memory for image: " + url);
                }
                size_t total_read = 0;
                while (total_read < content_length) {
                    auto ret = http->Read(data.get() + total_read, content_length - total_read);
                    if (!ret) {
                        return std::unexpected("Failed to download image: " + url);
                    }
                    if (*ret == 0) {
                        break;
                    }
                    total_read += *ret;
                }
                http->Close();

                auto image = std::make_unique<LvglAllocatedImage>(data.release(), total_read);
                if (!image->IsValid()) {
                    return std::unexpected("Downloaded image is invalid: " + url);
                }
                display->SetPreviewImage(std::move(image));
                return true;
            });
#endif  // CONFIG_LV_USE_SNAPSHOT
    }
#endif  // HAVE_LVGL

    // Assets download url (always registered — Settings storage works regardless of partition
    // layout)
    AddUserOnlyTool("self.assets.set_download_url", "Set the download url for the assets",
                    PropertyList({Property("url", kPropertyTypeString)}),
                    [](const PropertyList& properties) -> ReturnValue {
                        auto url = properties["url"].value<std::string>();
                        Settings settings("assets", true);
                        settings.SetString("download_url", url);
                        return true;
                    });
}
