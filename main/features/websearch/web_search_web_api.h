#ifndef WEB_SEARCH_WEB_API_H
#define WEB_SEARCH_WEB_API_H

class WebServer;

// Endpoints behind the "Веб-поиск" card of the System tab. Both builds register
// them, so the page never hits a 404; the fields differ by build:
//   CONFIG_WEB_SEARCH_APPS_SCRIPT=y (proxy):
//     GET  /api/websearch - {mode:"apps_script", deployment_id, token, configured}
//     POST /api/websearch - {"deployment_id":"...","token":"..."}
//   otherwise (the upstream Tavily tool):
//     GET  /api/websearch - {mode:"tavily", api_key, configured, max_length}
//     POST /api/websearch - {"api_key":"..."}; the masked placeholder and an
//                           empty value keep or clear the saved key.
class WebSearchWebApi {
public:
    static void Register(WebServer& server);
};

#endif  // WEB_SEARCH_WEB_API_H
