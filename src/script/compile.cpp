// Compiling .ms files into a ScriptBundle, and finding each page's handlers;
// and evaluating declaration and config files as data.

#include <algorithm>
#include <chrono>
#include <cctype>
#include <future>
#include <set>

#include "bridge.h"
#include "host_impl.h"

namespace fourfold {

using MiniScript::CompiledProgram;
using MiniScript::String;
using MiniScript::Value;

namespace {

std::string codeFileName(const RelPath& path) {
    return "code/" + path.str();
}

bool isIdentifier(const std::string& s) {
    if (s.empty() || !(std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_')) return false;
    for (char c : s) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) return false;
    }
    return true;
}

// Compiles a stub (a line or two) to a program that many VMs can run, in one
// go; whole files go through compileInSlices. On an error, returns a null
// program and sets `error`.
CompiledProgram compileProgram(const std::string& source, const std::string& fileName, Value* error) {
    return MiniScript::Interpreter::CompileProgram(String(source.data(), source.size()), String(fileName.c_str()),
                                                   error);
}

// How many source lines to compile in one task on the script thread: a couple
// of milliseconds' work (MS2 compiles roughly 6 to 20 µs a line), about one
// batch of VM slices (kPumpBatch), so requests don't wait long behind a large
// file's compile. A slice is at least one top-level statement, however long.
constexpr int32_t kCompileSliceLines = 200;

// Called with the compiled program, or with a null program and the error.
using CompiledThen = std::function<void(CompiledProgram, Value error)>;

// Runs one slice of `job`, then posts the next, until it's done; then calls
// `then`. Between slices the loop serves requests (and VMs may collect
// garbage: the job keeps what it has compiled alive).
void stepCompile(EventLoop* loop, MiniScript::CompileJob job, CompiledThen then) {
    if (!job.Step(kCompileSliceLines)) {
        loop->post([loop, job, then] { stepCompile(loop, job, then); });
        return;
    }
    Value error = job.Error();
    then(job.Program(), error);
}

// Compiles a whole .ms file, a program or (`asImport`) a lib module, a
// slice at a time on the script thread's loop; the first slice runs now.
void compileInSlices(EventLoop* loop, const std::string& source, const std::string& fileName, bool asImport,
                     CompiledThen then) {
    MiniScript::CompileJob job =
        MiniScript::CompileJob::New(String(source.data(), source.size()), String(fileName.c_str()), asImport);
    stepCompile(loop, job, std::move(then));
}

Diagnostic diagnosticFrom(const ScriptError& e) {
    return {Diagnostic::Severity::Error, e.file, e.line, e.message};
}

// Compiles "_ff_result = <call>" once per distinct call, shared by all pages.
const CompiledProgram* stubFor(const std::string& call, std::map<std::string, CompiledProgram>& cache) {
    auto it = cache.find(call);
    if (it != cache.end()) return &it->second;
    Value error;
    CompiledProgram program = compileProgram("_ff_result = " + call, "(fourfold)", &error);
    if (!error.IsNull()) return nullptr;   // can't happen: names are checked identifiers
    return &cache.emplace(call, program).first->second;
}

// The call a stub makes: "render(_ff_req)", or "get.more" for a handler
// declared without a parameter.
std::string callFor(const std::string& target, Value function) {
    bool takesReq = function.FunctionDef().ParamNames().Count() > 0;
    return takesReq ? target + "(_ff_req)" : target;
}

// What a file's code refers to, found by scanning its tokens: whether it
// names the `session` global, and which libs it imports.
struct References {
    bool session = false;
    bool db = false;              // names the `db` global
    std::set<std::string> imports;
    bool dynamicImport = false;   // import of something other than a string literal
};

References scanReferences(const std::string& source) {
    References refs;
    size_t i = 0, n = source.size();
    char prevSignificant = 0;     // the last non-space character before this token
    bool afterImport = false;
    while (i < n) {
        char c = source[i];
        if (c == '/' && i + 1 < n && source[i + 1] == '/') {   // comment
            while (i < n && source[i] != '\n') i++;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            i++;
            continue;
        }
        if (c == '"') {   // string; "" is a quote inside it
            i++;
            std::string text;
            while (i < n) {
                if (source[i] == '"') {
                    if (i + 1 < n && source[i + 1] == '"') {
                        text += '"';
                        i += 2;
                        continue;
                    }
                    break;
                }
                text += source[i++];
            }
            i++;
            if (afterImport) refs.imports.insert(text);
            afterImport = false;
            prevSignificant = '"';
            continue;
        }
        if (afterImport && c != '(') {
            refs.dynamicImport = true;
            afterImport = false;
        }
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_' || (static_cast<unsigned char>(c) & 0x80)) {
            size_t start = i;
            while (i < n && (std::isalnum(static_cast<unsigned char>(source[i])) || source[i] == '_' ||
                             (static_cast<unsigned char>(source[i]) & 0x80))) {
                i++;
            }
            std::string word = source.substr(start, i - start);
            bool member = prevSignificant == '.';   // x.session isn't the global
            // formState and reshow keep a form's state in the session.
            if (!member && (word == "session" || word == "formState" || word == "reshow")) refs.session = true;
            if (!member && word == "db") refs.db = true;
            afterImport = !member && word == "import";
            prevSignificant = 'a';
            continue;
        }
        prevSignificant = c;
        i++;
    }
    if (afterImport) refs.dynamicImport = true;
    return refs;
}

}  // namespace

namespace {

// One compile in progress, on the script thread. Each step is a lib, a page,
// a job file, a migration or the seed; it compiles its file(s) a slice at a
// time, each slice its own posted task (see compileInSlices), and posts the
// next step when it's done (for a page, when the discovery run of its top
// level ends).
struct BundleCompile : std::enable_shared_from_this<BundleCompile> {
    ScriptHost::Impl* host = nullptr;
    const std::vector<CodeFile>* pages = nullptr;
    const std::vector<CodeFile>* libs = nullptr;
    const std::vector<CodeFile>* jobs = nullptr;
    const std::vector<MigrationScript>* migrations = nullptr;
    const std::optional<CodeFile>* seed = nullptr;
    std::shared_ptr<ScriptSources> ownedSources;   // when compiling only some files
    std::function<void(CompiledScripts)> done;

    CompiledScripts out;
    std::unique_ptr<ScriptBundle> bundle = std::make_unique<ScriptBundle>();
    std::map<std::string, References> libRefs;   // by import name
    std::map<std::string, CompiledProgram> stubCache;
    bool failed = false;
    size_t next = 0;   // the next step: libs first, then pages, jobs, migrations and the seed

    void error(ScriptError e) {
        out.diagnostics.push_back(diagnosticFrom(e));
        failed = true;
    }

    void postNext() {
        auto self = shared_from_this();
        host->loop->post([self] { self->step(); });
    }

    void step() {
        size_t i = next++;
        size_t nLibs = libs->size(), nPages = pages->size(), nJobs = jobs->size(), nMigrations = migrations->size();
        // Each of these posts the next step when it's done.
        if (i < nLibs) {
            compileLib((*libs)[i]);
        } else if (i - nLibs < nPages) {
            compilePage((*pages)[i - nLibs], false);
        } else if (i - nLibs - nPages < nJobs) {
            compilePage((*jobs)[i - nLibs - nPages], true);
        } else if (i - nLibs - nPages - nJobs < nMigrations) {
            compileMigration((*migrations)[i - nLibs - nPages - nJobs]);
        } else if (i - nLibs - nPages - nJobs == nMigrations && seed->has_value()) {
            compileSeed(**seed);
        } else {
            if (!failed) out.bundle = makeBundlePtr(std::move(bundle));
            bundle.reset();
            auto finished = std::move(done);
            finished(std::move(out));
        }
    }

    void compileLib(const CodeFile& lib) {
        std::string fileName = codeFileName(lib.path());
        std::string_view name = lib.path().name();
        std::string importName(name.substr(0, name.size() - lib.path().extension().size()));
        if (!isIdentifier(importName)) {
            error({"can't be imported: the name before .ms must be a valid identifier", fileName, 0});
            postNext();
            return;
        }
        auto self = shared_from_this();
        const CodeFile* file = &lib;   // the sources outlive the job
        compileInSlices(host->loop.get(), lib.contents(), fileName, true,
                        [self, file, fileName, importName](CompiledProgram module, Value compileError) {
                            if (!compileError.IsNull()) {
                                self->error(scriptErrorFrom(compileError, fileName));
                            } else {
                                self->bundle->libs[importName] = module;
                                self->libRefs[importName] = scanReferences(file->contents());
                            }
                            self->postNext();
                        });
    }

    // A migration: compiled now, run only when it's applied. It may import
    // only its folder's helpers (never code/lib/, which may change after it
    // was applied); a single file imports nothing, and can't use `db`.
    // Compiles its helpers, then its main file, one after another.
    struct MigrationCompile {
        const MigrationScript* m = nullptr;
        MigrationProgram program;
        std::set<std::string> helperNames;
        std::vector<std::pair<std::string, References>> refs;   // by file name
        bool ok = true;
    };

    void compileMigration(const MigrationScript& m) {
        auto mc = std::make_shared<MigrationCompile>();
        mc->m = &m;   // the sources outlive the job
        mc->program.fileName = codeFileName(m.main.path());
        compileMigrationHelper(mc, 0);
    }

    // Compiles helper `index` of the migration, or once they're all done, its
    // main file.
    void compileMigrationHelper(std::shared_ptr<MigrationCompile> mc, size_t index) {
        auto self = shared_from_this();
        const MigrationScript& m = *mc->m;
        if (index == m.helpers.size()) {
            const std::string& mainName = mc->program.fileName;
            compileInSlices(host->loop.get(), m.main.contents(), mainName, false,
                            [self, mc](CompiledProgram compiled, Value compileError) {
                                self->finishMigration(*mc, compiled, compileError);
                                self->postNext();
                            });
            return;
        }
        const CodeFile& helper = m.helpers[index];
        std::string fileName = codeFileName(helper.path());
        std::string_view base = helper.path().name();
        std::string importName(base.substr(0, base.size() - 3));
        compileInSlices(host->loop.get(), helper.contents(), fileName, true,
                        [self, mc, index, fileName, importName](CompiledProgram module, Value compileError) {
                            if (!compileError.IsNull()) {
                                self->error(scriptErrorFrom(compileError, fileName));
                                mc->ok = false;
                            } else {
                                mc->program.helpers[importName] = module;
                                mc->helperNames.insert(importName);
                                mc->refs.emplace_back(fileName, scanReferences(mc->m->helpers[index].contents()));
                            }
                            self->compileMigrationHelper(mc, index + 1);
                        });
    }

    // With the migration's files compiled: check what they import and use,
    // and add it to the bundle.
    void finishMigration(MigrationCompile& mc, const CompiledProgram& compiled, const Value& compileError) {
        const MigrationScript& m = *mc.m;
        const std::string& mainName = mc.program.fileName;
        if (!compileError.IsNull()) {
            error(scriptErrorFrom(compileError, mainName));
            return;
        }
        mc.program.compiled = compiled;
        mc.refs.emplace_back(mainName, scanReferences(m.main.contents()));
        bool ok = mc.ok;
        for (const auto& [fileName, r] : mc.refs) {
            if (!m.folder && r.db) {
                error({"uses db: a migration that uses the database must be a folder, with migrate.ms and its own "
                       "queries (code/migrations/" + m.name + "/)",
                       fileName, 0});
                ok = false;
            }
            if (r.dynamicImport) {
                error({"a migration's import must name one of its folder's files, in quotes", fileName, 0});
                ok = false;
            }
            for (const std::string& name : r.imports) {
                if (mc.helperNames.count(name)) continue;
                error({m.folder ? "imports \"" + name + "\", which isn't in its folder: a migration can't import "
                                  "app code (it may change later); copy what it needs into code/migrations/" +
                                  m.name + "/"
                                : "imports \"" + name + "\": a single-file migration can't import anything; make it a "
                                  "folder, and copy what it needs into it",
                       fileName, 0});
                ok = false;
            }
        }
        const CompiledProgram* stub = stubFor("migrate", stubCache);
        if (!ok || !stub) return;
        mc.program.stub = {*stub};
        bundle->migrations.emplace(m.number, std::move(mc.program));
    }

    // code/seed.ms: its top level is the seed. Like a page, it may import
    // code/lib/.
    void compileSeed(const CodeFile& file) {
        std::string fileName = codeFileName(file.path());
        auto self = shared_from_this();
        compileInSlices(host->loop.get(), file.contents(), fileName, false,
                        [self, fileName](CompiledProgram compiled, Value compileError) {
                            if (!compileError.IsNull()) {
                                self->error(scriptErrorFrom(compileError, fileName));
                            } else {
                                PageProgram program;
                                program.fileName = fileName;
                                program.compiled = compiled;
                                self->bundle->seed = std::move(program);
                            }
                            self->postNext();
                        });
    }

    // Whether code with these references can reach `session`,
    // directly or through the libs it imports (and theirs).
    bool usesSession(const References& refs) const {
        if (refs.session) return true;
        std::set<std::string> seen;
        std::vector<std::string> todo(refs.imports.begin(), refs.imports.end());
        if (refs.dynamicImport) {
            for (const auto& [name, r] : libRefs) todo.push_back(name);
        }
        while (!todo.empty()) {
            std::string name = todo.back();
            todo.pop_back();
            if (!seen.insert(name).second) continue;
            auto it = libRefs.find(name);
            if (it == libRefs.end()) continue;
            if (it->second.session) return true;
            todo.insert(todo.end(), it->second.imports.begin(), it->second.imports.end());
            if (it->second.dynamicImport) {
                for (const auto& [other, r] : libRefs) todo.push_back(other);
            }
        }
        return false;
    }

    // A page's .ms file, or (`jobFile`) one in code/jobs/.
    void compilePage(const CodeFile& file, bool jobFile) {
        std::string fileName = codeFileName(file.path());
        auto self = shared_from_this();
        const CodeFile* f = &file;   // the sources outlive the job
        compileInSlices(host->loop.get(), file.contents(), fileName, false,
                        [self, f, fileName, jobFile](CompiledProgram compiled, Value compileError) {
                            if (!compileError.IsNull()) {
                                self->error(scriptErrorFrom(compileError, fileName));
                                self->postNext();
                                return;
                            }
                            self->discoverPage(*f, fileName, jobFile, compiled);
                        });
    }

    // With a page (or job file) compiled: find its handlers by running the
    // top level, as each request will, in slices among the requests being
    // served. The run's end posts the next step.
    void discoverPage(const CodeFile& file, const std::string& fileName, bool jobFile, const CompiledProgram& compiled) {
        auto run = std::make_unique<Run>();
        run->kind = Run::Kind::Discovery;
        run->jobFile = jobFile;
        run->host = host;
        run->fileName = fileName;
        run->libs = &bundle->libs;
        auto self = shared_from_this();
        RelPath path = file.path();
        bool session = usesSession(scanReferences(file.contents()));
        run->discovered = [self, path, compiled, session, jobFile](Run& r, const HandlerOutcome& outcome) {
            if (outcome.kind == HandlerOutcome::Kind::Error) {
                self->error(outcome.error);
            } else if (jobFile) {
                self->discoverJobs(r, path, compiled);
            } else {
                self->discover(r, path, compiled, session);
            }
            self->postNext();
        };
        prepareInterpreter(*run, compiled);
        host->schedule(std::move(run));
    }

    // Reads a job file's jobs (the `job` map) from the globals its top
    // level left.
    void discoverJobs(Run& run, const RelPath& path, const CompiledProgram& compiled) {
        const std::string& fileName = run.fileName;
        PageProgram program;
        program.fileName = fileName;
        program.compiled = compiled;
        PageHandlers handlers;
        bool ok = true;
        Value map = run.interp.GetGlobalValue("job");
        if (!map.IsMap()) {
            error({"job must stay a map of job functions (job.cleanup = function(args) ... end function)", fileName, 0});
            return;
        }
        MiniScript::MapIterator it = map.Iterator();
        Value key, value;
        while (MiniScript::map_iterator_next(&it, &key, &value)) {
            std::string name = key.IsString() ? toStdString(key) : "";
            if (!isIdentifier(name)) {
                error({"job has a key that isn't a valid name: " + toStdString(key), fileName, 0});
                ok = false;
                continue;
            }
            std::string label = "job." + name;
            if (!value.IsFuncRef()) {
                error({label + " must be a function", fileName, 0});
                ok = false;
                continue;
            }
            if (value.FunctionDef().ParamNames().Count() > 1) {
                error({label + " takes one parameter, args (or none)", fileName, 0});
                ok = false;
                continue;
            }
            if (const CompiledProgram* stub = stubFor(callFor(label, value), stubCache)) {
                handlers.job.push_back(name);
                program.stubs[label] = {*stub};
            }
        }
        std::sort(handlers.job.begin(), handlers.job.end());
        if (!ok) return;
        out.pages[path] = handlers;
        bundle->pages.emplace(path, std::move(program));
    }

    // Reads a page's handlers from the globals its top level left.
    void discover(Run& run, const RelPath& path, const CompiledProgram& compiled, bool usesSession) {
        const std::string& fileName = run.fileName;
        PageProgram program;
        program.fileName = fileName;
        program.compiled = compiled;
        PageHandlers handlers;
        handlers.usesSession = usesSession;
        bool pageOk = true;
        auto pageError = [&](const std::string& message) {
            error({message, fileName, 0});
            pageOk = false;
        };

        // access = "login" (overview §5): read now, at compile time. The top
        // level has no data, session or files here, so the declaration can't
        // depend on anything but the code (R10).
        Value access = run.interp.GetGlobalValue("access");
        if (!access.IsNull()) {
            std::string why;
            std::optional<Datum> d = toDatum(access, why);
            if (!d) {
                pageError("access must be \"login\", a role name, or a list of role names; it " + why);
            } else {
                handlers.access = std::move(*d);
            }
        }

        // form.sign = {...} (overview §4, Forms and validation): read now,
        // like access, and checked by the compiler.
        Value forms = run.interp.GetGlobalValue("form");
        if (!forms.IsMap()) {
            pageError("form must stay a map of form declarations (form.sign = {...})");
        } else {
            MiniScript::MapIterator it = forms.Iterator();
            Value key, value;
            while (MiniScript::map_iterator_next(&it, &key, &value)) {
                std::string name = key.IsString() ? toStdString(key) : "";
                if (!isIdentifier(name)) {
                    pageError("form has a key that isn't a valid name: " + toStdString(key));
                    continue;
                }
                std::string why;
                std::optional<Datum> d = toDatum(value, why);
                if (!d) {
                    pageError("form." + name + " must be a map of fields; it " + why);
                    continue;
                }
                handlers.forms.emplace(name, std::move(*d));
            }
        }

        Value render = run.interp.GetGlobalValue("render");
        if (!render.IsNull()) {
            if (!render.IsFuncRef()) {
                pageError("render must be a function");
            } else if (const CompiledProgram* stub = stubFor(callFor("render", render), stubCache)) {
                handlers.render = true;
                program.stubs["render"] = {*stub};
            }
        }
        for (const char* method : {"get", "post", "webhook"}) {
            Value map = run.interp.GetGlobalValue(method);
            if (!map.IsMap()) {
                pageError(std::string(method) + " must stay a map of handler functions");
                continue;
            }
            std::vector<std::string>& names = std::string(method) == "get"    ? handlers.get
                                              : std::string(method) == "post" ? handlers.post
                                                                              : handlers.webhook;
            MiniScript::MapIterator it = map.Iterator();
            Value key, value;
            while (MiniScript::map_iterator_next(&it, &key, &value)) {
                std::string name = key.IsString() ? toStdString(key) : "";
                if (!isIdentifier(name)) {
                    pageError(std::string(method) + " has a key that isn't a valid name: " + toStdString(key));
                    continue;
                }
                std::string label = std::string(method) + "." + name;
                if (!value.IsFuncRef()) {
                    pageError(label + " must be a function");
                    continue;
                }
                if (const CompiledProgram* stub = stubFor(callFor(label, value), stubCache)) {
                    names.push_back(name);
                    program.stubs[label] = {*stub};
                }
            }
            std::sort(names.begin(), names.end());
        }

        if (pageOk) {
            out.pages[path] = handlers;
            bundle->pages.emplace(path, std::move(program));
        }
    }
};

}  // namespace

namespace {

// The libs whose import names are in `names`, and those they import in turn
// (all of them, if any of these files imports by something other than a
// string literal).
std::vector<CodeFile> libsReachedFrom(const std::vector<const std::string*>& sources, const std::vector<CodeFile>& libs) {
    std::map<std::string, const CodeFile*> byName;
    for (const CodeFile& lib : libs) {
        std::string_view name = lib.path().name();
        byName[std::string(name.substr(0, name.size() - lib.path().extension().size()))] = &lib;
    }
    std::set<std::string> reached;
    std::vector<std::string> todo;
    bool all = false;
    auto follow = [&](const std::string& source) {
        References refs = scanReferences(source);
        if (refs.dynamicImport) all = true;
        todo.insert(todo.end(), refs.imports.begin(), refs.imports.end());
    };
    for (const std::string* source : sources) follow(*source);
    while (!todo.empty() && !all) {
        std::string name = todo.back();
        todo.pop_back();
        auto it = byName.find(name);
        if (it == byName.end() || !reached.insert(name).second) continue;
        follow(it->second->contents());
    }
    if (all) return libs;
    std::vector<CodeFile> out;
    for (const CodeFile& lib : libs) {
        std::string_view name = lib.path().name();
        if (reached.count(std::string(name.substr(0, name.size() - lib.path().extension().size())))) {
            out.push_back(lib);
        }
    }
    return out;
}

}  // namespace

void ScriptHost::Impl::compile(const ScriptSources& sources, std::function<void(CompiledScripts)> done) {
    auto job = std::make_shared<BundleCompile>();
    job->host = this;
    const ScriptSources* use = &sources;
    if (sources.only) {
        // Only some files: the job keeps its own, smaller, set of sources.
        auto partial = std::make_shared<ScriptSources>();
        std::vector<const std::string*> chosen;
        for (const CodeFile& f : sources.pages) {
            if (sources.only->count(f.path())) partial->pages.push_back(f);
        }
        for (const CodeFile& f : sources.jobs) {
            if (sources.only->count(f.path())) partial->jobs.push_back(f);
        }
        for (const CodeFile& f : partial->pages) chosen.push_back(&f.contents());
        for (const CodeFile& f : partial->jobs) chosen.push_back(&f.contents());
        partial->libs = libsReachedFrom(chosen, sources.libs);
        job->ownedSources = partial;
        use = partial.get();
    }
    job->pages = &use->pages;
    job->libs = &use->libs;
    job->jobs = &use->jobs;
    job->migrations = &use->migrations;
    job->seed = &use->seed;
    job->done = std::move(done);
    job->step();
}

namespace {

// What a data file's run may use: about a tenth of a request's budget. A
// declaration or config file only builds maps and lists.
constexpr uint64_t kDataInstructions = 1'000'000;

}  // namespace

void ScriptHost::Impl::evaluate(const std::string& source, const std::string& fileName, const std::string& global,
                                std::function<void(EvaluatedData)> done) {
    compileInSlices(loop.get(), source, fileName, false,
                    [this, fileName, global, done](CompiledProgram compiled, Value compileError) {
                        if (!compileError.IsNull()) {
                            EvaluatedData out;
                            out.error = scriptErrorFrom(compileError, fileName);
                            done(std::move(out));
                            return;
                        }
                        runData(compiled, fileName, global, done);
                    });
}

// With a declaration or config file compiled: run it, and read `global`.
void ScriptHost::Impl::runData(const CompiledProgram& compiled, const std::string& fileName, const std::string& global,
                               std::function<void(EvaluatedData)> done) {
    auto run = std::make_unique<Run>();
    run->kind = Run::Kind::Data;
    run->host = this;
    run->fileName = fileName;
    run->instructionLimit = kDataInstructions;
    run->discovered = [global, fileName, done](Run& r, const HandlerOutcome& outcome) {
        EvaluatedData out;
        if (outcome.kind == HandlerOutcome::Kind::Error) {
            out.error = outcome.error;
        } else {
            std::string why;
            Value v = r.interp.GetGlobalValue(String(global.c_str()));
            std::optional<Datum> d = toDatum(v, why);
            if (v.IsError()) {
                out.error = scriptErrorFrom(v, fileName);   // a failed call, like data.get here
            } else if (!d) {
                out.error = ScriptError{global + " " + why + " (only numbers, strings, lists and maps are allowed here)",
                                        fileName, 0};
            } else {
                out.value = std::move(*d);
            }
        }
        done(std::move(out));
    };
    prepareInterpreter(*run, compiled);   // the interpreter keeps it alive
    schedule(std::move(run));
}

namespace {

EvaluatedData evaluateOnScriptThread(ScriptHost::Impl* impl, std::string source, std::string fileName,
                                     std::string global) {
    auto finished = std::make_shared<std::promise<EvaluatedData>>();
    std::future<EvaluatedData> result = finished->get_future();
    impl->loop->post([impl, source = std::move(source), fileName, global = std::move(global), finished] {
        impl->evaluate(source, fileName, global, [finished](EvaluatedData out) { finished->set_value(std::move(out)); });
    });
    try {
        return result.get();
    } catch (const std::future_error&) {
        EvaluatedData out;
        out.error = ScriptError{"the script host stopped while evaluating", fileName, 0};
        return out;
    }
}

}  // namespace

EvaluatedData ScriptHost::evaluate(const CodeFile& file, const std::string& global) {
    return evaluateOnScriptThread(impl_.get(), file.contents(), codeFileName(file.path()), global);
}

EvaluatedData ScriptHost::evaluate(const ConfigFile& file, const std::string& global) {
    return evaluateOnScriptThread(impl_.get(), file.contents(), file.name(), global);
}

}  // namespace fourfold
