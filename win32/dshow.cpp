// DirectShow filter graph used for the intro movies. There is no decoder yet: every movie reports
// that it has already stopped, so the game moves straight on.
#include "win32.h"

#include "com.h"

#include <cstring>
#include <map>
#include <mutex>
#include <vector>

namespace w32 {

using namespace rt;

namespace {

constexpr uint32_t E_NOINTERFACE = 0x80004002, E_ABORT = 0x80004004;

// One guest object per interface, all sharing the graph: extra field holds the graph's IGraphBuilder.
enum Iface { GRAPH, CONTROL, EVENT, VIDEO, AUDIO, SEEKING, COUNT };
uint32_t g_vt[COUNT];
const uint32_t kIids[COUNT] = {0x56A868A9, 0x56A868B1, 0x56A868C0, 0x56A868B4, 0x56A868B3, 0x36B73880};

uint32_t graph_of(uint32_t obj) { return rd32(obj + kComHdr); }

struct Graph {
    uint32_t hwnd = 0, msg = 0, lparam = 0;
    bool complete = false;
};
std::mutex g_m;
std::map<uint32_t, Graph> g_graphs;

W32(QueryInterface) {
    uint32_t iid = rd32(a[1]), graph = graph_of(a[0]);
    if (iid == 0x56A8689F) // IFilterGraph
        iid = kIids[GRAPH];
    if (iid == 0x56A868B6) // IMediaEvent
        iid = kIids[EVENT];
    for (int i = 0; i < COUNT; i++) {
        if (iid != kIids[i])
            continue;
        uint32_t o = i == GRAPH ? graph : com_new(g_vt[i], 4);
        if (i != GRAPH)
            wr32(o + kComHdr, graph);
        wr32(a[2], o);
        return 0;
    }
    log("dshow: QueryInterface %08x unsupported", iid);
    wr32(a[2], 0);
    return E_NOINTERFACE;
}

W32(Ok1) { return 0; }
W32(Ok2) { return 0; }
W32(Ok3) { return 0; }
W32(Ok4) { return 0; }
W32(Ok5) { return 0; }
W32(Ok6) { return 0; }
W32(Ok8) { return 0; }
// Property getters: one out argument.
W32(Get) {
    wr32(a[1], 0);
    return 0;
}

W32(RenderFile) {
    log("dshow: RenderFile %s", get_wstr(a[1]).c_str());
    return 0;
}
W32(GetState) {
    wr32(a[2], 0); // State_Stopped: the movie is over
    return 0;
}
// Running finishes at once: queue EC_COMPLETE and tell the notify window.
W32(Run) {
    Graph g;
    {
        std::lock_guard<std::mutex> l(g_m);
        Graph &s = g_graphs[graph_of(a[0])];
        s.complete = true;
        g = s;
    }
    if (g.hwnd && g.msg)
        post_message(g.hwnd, g.msg, 0, g.lparam);
    return 0;
}
W32(SetNotifyWindow) {
    std::lock_guard<std::mutex> l(g_m);
    Graph &g = g_graphs[graph_of(a[0])];
    g.hwnd = a[1];
    g.msg = a[2];
    g.lparam = a[3];
    return 0;
}
W32(GetEvent) {
    std::lock_guard<std::mutex> l(g_m);
    Graph &g = g_graphs[graph_of(a[0])];
    if (!g.complete)
        return E_ABORT;
    g.complete = false;
    wr32(a[1], 1); // EC_COMPLETE
    wr32(a[2], 0);
    wr32(a[3], 0);
    return 0;
}
W32(WaitForCompletion) {
    wr32(a[2], 1); // EC_COMPLETE
    return 0;
}
W32(GetEventHandle) {
    wr32(a[1], 0);
    return 0;
}
W32(Get4) {
    for (int i = 1; i <= 4; i++)
        if (a[i])
            wr32(a[i], 0);
    return 0;
}

std::vector<ComMethod> unknown() {
    return {{"QueryInterface", QueryInterface, 3}, {"AddRef", com_addref, 1}, {"Release", com_release, 1}};
}
std::vector<ComMethod> dispatch() {
    auto m = unknown();
    m.insert(m.end(), {{"GetTypeInfoCount", Get, 2},
                       {"GetTypeInfo", Ok4, 4},
                       {"GetIDsOfNames", Ok6, 6},
                       {"Invoke", Ok8, 9}});
    return m;
}
std::vector<ComMethod> operator+(std::vector<ComMethod> a, const std::vector<ComMethod> &b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

void build_vtables() {
    if (g_vt[GRAPH])
        return;
    g_vt[GRAPH] = com_vtable("IGraphBuilder",
                             unknown() + std::vector<ComMethod>{{"AddFilter", Ok3, 3},
                                                                {"RemoveFilter", Ok2, 2},
                                                                {"EnumFilters", nullptr, 2},
                                                                {"FindFilterByName", nullptr, 3},
                                                                {"ConnectDirect", Ok4, 4},
                                                                {"Reconnect", Ok2, 2},
                                                                {"Disconnect", Ok2, 2},
                                                                {"SetDefaultSyncSource", Ok1, 1},
                                                                {"Connect", Ok3, 3},
                                                                {"Render", Ok2, 2},
                                                                {"RenderFile", RenderFile, 3},
                                                                {"AddSourceFilter", nullptr, 4},
                                                                {"SetLogFile", Ok2, 2},
                                                                {"Abort", Ok1, 1},
                                                                {"ShouldOperationContinue", Ok1, 1}},
                             18);
    g_vt[CONTROL] = com_vtable("IMediaControl",
                               dispatch() + std::vector<ComMethod>{{"Run", Run, 1},
                                                                   {"Pause", Ok1, 1},
                                                                   {"Stop", Ok1, 1},
                                                                   {"GetState", GetState, 3},
                                                                   {"RenderFile", RenderFile, 2},
                                                                   {"AddSourceFilter", nullptr, 3},
                                                                   {"get_FilterCollection", Get, 2},
                                                                   {"get_RegFilterCollection", Get, 2},
                                                                   {"StopWhenReady", Ok1, 1}},
                               16);
    g_vt[EVENT] = com_vtable("IMediaEventEx",
                             dispatch() + std::vector<ComMethod>{{"GetEventHandle", GetEventHandle, 2},
                                                                 {"GetEvent", GetEvent, 5},
                                                                 {"WaitForCompletion", WaitForCompletion, 3},
                                                                 {"CancelDefaultHandling", Ok2, 2},
                                                                 {"RestoreDefaultHandling", Ok2, 2},
                                                                 {"FreeEventParams", Ok4, 4},
                                                                 {"SetNotifyWindow", SetNotifyWindow, 4},
                                                                 {"SetNotifyFlags", Ok2, 2},
                                                                 {"GetNotifyFlags", Get, 2}},
                             16);
    // IVideoWindow: 26 property accessors (one argument each), then the methods.
    std::vector<ComMethod> video;
    static const char *props[] = {"Caption",  "WindowStyle", "WindowStyleEx", "AutoShow",          "WindowState",
                                  "BackgroundPalette", "Visible", "Left",   "Width", "Top", "Height", "Owner",
                                  "MessageDrain"};
    for (const char *p : props) {
        video.push_back({strdup((std::string("put_") + p).c_str()), Ok2, 2});
        video.push_back({strdup((std::string("get_") + p).c_str()), Get, 2});
    }
    video.insert(video.end(), {{"get_BorderColor", Get, 2},
                               {"put_BorderColor", Ok2, 2},
                               {"get_FullScreenMode", Get, 2},
                               {"put_FullScreenMode", Ok2, 2},
                               {"SetWindowForeground", Ok2, 2},
                               {"NotifyOwnerMessage", Ok5, 5},
                               {"SetWindowPosition", Ok5, 5},
                               {"GetWindowPosition", Get4, 5},
                               {"GetMinIdealImageSize", Get4, 3},
                               {"GetMaxIdealImageSize", Get4, 3},
                               {"GetRestorePosition", Get4, 5},
                               {"HideCursor", Ok2, 2},
                               {"IsCursorHidden", Get, 2}});
    g_vt[VIDEO] = com_vtable("IVideoWindow", dispatch() + video, 7 + int(video.size()));
    g_vt[AUDIO] = com_vtable("IBasicAudio",
                             dispatch() + std::vector<ComMethod>{{"put_Volume", Ok2, 2},
                                                                 {"get_Volume", Get, 2},
                                                                 {"put_Balance", Ok2, 2},
                                                                 {"get_Balance", Get, 2}},
                             11);
    g_vt[SEEKING] = com_vtable("IMediaSeeking", unknown(), 20);
}

} // namespace

// CLSID_FilterGraph {E436EBB3-524F-11CE-9F53-0020AF0BA770}
uint32_t dshow_create(Ctx &c, uint32_t clsid, uint32_t iid, uint32_t out) {
    static const uint8_t kFilterGraph[16] = {0xB3, 0xEB, 0x36, 0xE4, 0x4F, 0x52, 0xCE, 0x11,
                                             0x9F, 0x53, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70};
    if (std::memcmp(ptr(clsid), kFilterGraph, 16) != 0)
        return 0x80040154; // REGDB_E_CLASSNOTREG
    build_vtables();
    uint32_t graph = com_new(g_vt[GRAPH], 4);
    wr32(graph + kComHdr, graph);
    uint32_t args[3] = {graph, iid, out};
    return QueryInterface(c, args);
}

} // namespace w32
