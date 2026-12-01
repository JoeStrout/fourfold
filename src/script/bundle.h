// ScriptBundle: the compiled .ms files of one app generation.
//
// The bytecode's constants are MiniScript values, so they live in the GC;
// each CompiledProgram keeps its own rooted while it exists. A bundle is
// therefore created, used, and destroyed only on the script thread. Its shared_ptr deleter
// takes care of the last: whichever thread lets go last, the bundle is
// destroyed on the script thread (see makeBundlePtr).
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "compiledapp/compiled_app.h"
#include "ms2.h"
#include "platform/event_loop.h"

namespace fourfold {

// A precompiled call to one handler: "_ff_result = get.more(_ff_req)".
struct HandlerStub {
    MiniScript::CompiledProgram compiled;
};

struct PageProgram {
    std::string fileName;   // "code/pages/hello.ms", as diagnostics and errors name it
    MiniScript::CompiledProgram compiled;
    std::map<std::string, HandlerStub> stubs;           // by HandlerRef::label()
};

// A migration's compiled MiniScript (overview §3, Migration files): its
// file's top level, then migrate() through `stub`; it imports only its
// folder's helpers.
struct MigrationProgram {
    std::string fileName;   // "code/migrations/003_backfill/migrate.ms"
    MiniScript::CompiledProgram compiled;
    HandlerStub stub;       // "_ff_result = migrate"
    std::map<std::string, MiniScript::CompiledProgram> helpers;   // by import name
};

class ScriptBundle {
public:
    ScriptBundle();
    ~ScriptBundle();

    // Bundles in existence, in the whole process (for leak tests).
    static int liveCount();

    ScriptBundle(const ScriptBundle&) = delete;
    ScriptBundle& operator=(const ScriptBundle&) = delete;

    std::map<RelPath, PageProgram> pages;               // by "pages/hello.ms"
    std::map<std::string, MiniScript::CompiledProgram> libs;   // by import name ("util")
    std::map<int, MigrationProgram> migrations;         // by number
    std::optional<PageProgram> seed;                    // code/seed.ms: its top level is the seed

    const PageProgram* page(const RelPath& source) const;
    const HandlerStub* stub(const HandlerRef& handler) const;
};

// Wraps a new bundle in a shared_ptr whose deleter destroys it on the script
// thread, if one is running.
std::shared_ptr<const ScriptBundle> makeBundlePtr(std::unique_ptr<ScriptBundle> bundle);

// Tells makeBundlePtr's deleters where the script thread is (null when no
// ScriptHost is running). Called by ScriptHost on its own thread.
void setBundleDisposalLoop(EventLoop* loop);

}  // namespace fourfold
