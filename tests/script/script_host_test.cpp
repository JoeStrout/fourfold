#include "script/script_host.h"

#include <atomic>
#include <chrono>
#include <future>
#include <mutex>
#include <thread>

#include "doctest.h"
#include "markdown/markdown.h"
#include "test_gate.h"
#include "partition/app_folder.h"
#include "template/template.h"
#include "temp_dir.h"

using namespace fourfold;
using fourfold::test::TempDir;
using SteadyClock = std::chrono::steady_clock;

namespace {

// An app folder on disk, its .ms files compiled by a ScriptHost.
struct Scripts {
    TempDir dir;
    std::unique_ptr<ScriptHost> host;
    CompiledScripts compiled;
    std::shared_ptr<CompiledApp> app = std::make_shared<CompiledApp>();
    std::vector<std::string> printed;
    std::mutex printedMutex;
    UserDirectory* users = nullptr;   // given to every run

    explicit Scripts(ScriptHostOptions options = testOptions()) {
        options.printOutput = [this](const std::string& file, const std::string& text) {
            std::lock_guard<std::mutex> lock(printedMutex);
            printed.push_back(file + ": " + text);
        };
        auto h = ScriptHost::create(std::move(options));
        REQUIRE(h.ok());
        host = std::move(h).value();
    }

    static ScriptHostOptions testOptions() {
        ScriptHostOptions o;
        o.testIntrinsics = true;
        o.budget.instructions = 2'000'000;
        o.budget.wallClock = std::chrono::milliseconds(3000);
        return o;
    }

    void write(const std::string& path, const std::string& text) { dir.write("code/" + path, text); }

    // Compiles every .ms file written so far, and parses the templates
    // (pages/*.html, pages/*.md, frags/*.html and frags/*.md) into the app,
    // as the compiler would.
    void compile() {
        std::vector<CodeFile> pages, libs;
        readFiles(pages, libs);
        compiled = host->compileScripts(pages, libs);
        app->scripts = compiled.bundle;
        parseTemplates();
    }

    void parseTemplates() {
        auto folder = AppFolder::open(dir.path(), AppFolder::Missing::Create);
        REQUIRE(folder.ok());
        auto code = folder.value().codeTree();
        REQUIRE(code.ok());
        auto listing = code.value().list();
        REQUIRE(listing.ok());
        FragmentMap frags;
        std::vector<std::pair<RelPath, CompiledTemplate>> pageTemplates;
        for (const CodeEntry& e : listing.value().files) {
            bool md = e.path.extension() == ".md";
            if (e.path.extension() != ".html" && !md) continue;
            bool isFrag = e.path.str().compare(0, 6, "frags/") == 0;
            TemplateKind kind = isFrag ? TemplateKind::Fragment : TemplateKind::Page;
            ParsedTemplate p = md ? parseMarkdownTemplate(code.value().read(e.path).value(), kind)
                                  : parseTemplate(code.value().read(e.path).value(), kind);
            REQUIRE_MESSAGE(p.ok(), (e.path.str() + ": " + (p.ok() ? "" : p.errors[0].message)));
            if (isFrag) {
                std::string name = e.path.str().substr(6);
                frags[name.substr(0, name.size() - e.path.extension().size())] = std::move(p.compiled);
            } else {
                pageTemplates.emplace_back(e.path, std::move(p.compiled));
            }
        }
        REQUIRE(resolveIncludes(frags).empty());
        app->templates = TemplateSet();
        for (auto& [path, t] : pageTemplates) {
            REQUIRE(resolveIncludes(t, frags).empty());
            app->templates.add(path, std::move(t));
        }
        app->templates.setFragments(std::move(frags));
    }

    // Every .ms file written so far: pages, and libs in code/lib/.
    void readFiles(std::vector<CodeFile>& pages, std::vector<CodeFile>& libs) {
        auto folder = AppFolder::open(dir.path(), AppFolder::Missing::Create);
        REQUIRE(folder.ok());
        auto code = folder.value().codeTree();
        REQUIRE(code.ok());
        auto listing = code.value().list();
        REQUIRE(listing.ok());
        RelPath lib = RelPath::parse("lib").value();
        for (const CodeEntry& e : listing.value().files) {
            if (e.path.extension() != ".ms") continue;
            auto file = code.value().read(e.path);
            REQUIRE(file.ok());
            (e.path.parent() == lib ? libs : pages).push_back(file.value());
        }
    }

    std::string diagnostics() const {
        std::string s;
        for (const Diagnostic& d : compiled.diagnostics) s += d.toString() + "\n";
        return s;
    }

    static HandlerRef handler(const std::string& source, const std::string& label) {
        HandlerRef h;
        h.source = RelPath::parse(source).value();
        if (label == "render") {
            h.kind = HandlerRef::Kind::Render;
            h.name = "render";
        } else {
            h.kind = label.compare(0, 4, "get.") == 0 ? HandlerRef::Kind::Get : HandlerRef::Kind::Post;
            h.name = label.substr(label.find('.') + 1);
        }
        return h;
    }

    // Starts a run; the future yields its outcome.
    std::future<HandlerOutcome> start(const std::string& source, const std::string& label,
                                      RequestFacts request = {}, RenderOptions renderOptions = {}) {
        auto promise = std::make_shared<std::promise<HandlerOutcome>>();
        auto future = promise->get_future();
        RunContext context;
        context.request = std::move(request);
        context.render = std::move(renderOptions);
        context.users = users;
        host->run(app, handler(source, label), TestGate::approve(), std::move(context),
                  [promise](HandlerOutcome o) { promise->set_value(std::move(o)); });
        return future;
    }

    HandlerOutcome call(const std::string& source, const std::string& label, RequestFacts request = {},
                        RenderOptions renderOptions = {}) {
        auto future = start(source, label, std::move(request), std::move(renderOptions));
        REQUIRE(future.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
        return future.get();
    }

    // Compiles a page with this source (and this template), and runs its
    // render.
    HandlerOutcome render(const std::string& source, RequestFacts request = {},
                          const std::string& html = "<!DOCTYPE html><p></p>") {
        write("pages/t.ms", source);
        write("pages/t.html", html);
        compile();
        REQUIRE_MESSAGE(compiled.bundle, diagnostics());
        return call("pages/t.ms", "render", std::move(request));
    }
};

const char* kindName(HandlerOutcome::Kind k) {
    switch (k) {
        case HandlerOutcome::Kind::Render: return "Render";
        case HandlerOutcome::Kind::Fragment: return "Fragment";
        case HandlerOutcome::Kind::Text: return "Text";
        case HandlerOutcome::Kind::Redirect: return "Redirect";
        case HandlerOutcome::Kind::Json: return "Json";
        case HandlerOutcome::Kind::Status: return "Status";
        case HandlerOutcome::Kind::NoContent: return "NoContent";
        case HandlerOutcome::Kind::Error: return "Error";
    }
    return "?";
}

// "Error: message (file:line)", for readable failures.
std::string describe(const HandlerOutcome& o) {
    std::string s = kindName(o.kind);
    if (o.kind == HandlerOutcome::Kind::Error) {
        s += ": " + o.error.message + " (" + o.error.file + ":" + std::to_string(o.error.line) + ")";
    }
    return s;
}

bool contains(const std::string& s, const std::string& part) {
    return s.find(part) != std::string::npos;
}

}  // namespace

TEST_CASE("ScriptHost: only one may exist at a time") {
    Scripts s;
    auto second = ScriptHost::create();
    REQUIRE_FALSE(second.ok());
    CHECK(second.error().code == ErrorCode::Conflict);
}

TEST_CASE("ScriptHost: compile errors name the file and line") {
    Scripts s;
    s.write("pages/ok.ms", "render = function(req)\n  return {}\nend function\n");
    s.write("pages/bad.ms", "x = 1\n\ny = (x +\n");
    s.compile();
    CHECK_FALSE(s.compiled.bundle);
    REQUIRE_EQ(s.compiled.diagnostics.size(), 1u);
    const Diagnostic& d = s.compiled.diagnostics[0];
    CHECK(d.severity == Diagnostic::Severity::Error);
    CHECK_EQ(d.file, "code/pages/bad.ms");
    CHECK(d.line >= 3);
}

TEST_CASE("ScriptHost: handlers are found by running the top level") {
    Scripts s;
    s.write("pages/g.ms",
            "render = function(req)\n  return {}\nend function\n"
            "get.zeta = function(req)\n  return \"z\"\nend function\n"
            "get.alpha = function\n  return \"a\"\nend function\n"
            "post.sign = function(req)\n  return null\nend function\n"
            "helper = function(x)\n  return x\nend function\n");
    s.write("pages/none.ms", "x = 42\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    const PageHandlers& g = s.compiled.pages.at(RelPath::parse("pages/g.ms").value());
    CHECK(g.render);
    CHECK_EQ(g.get, std::vector<std::string>{"alpha", "zeta"});
    CHECK_EQ(g.post, std::vector<std::string>{"sign"});
    const PageHandlers& none = s.compiled.pages.at(RelPath::parse("pages/none.ms").value());
    CHECK_FALSE(none.render);
    CHECK(none.get.empty());

    // A handler declared without a parameter is called without one.
    HandlerOutcome a = s.call("pages/g.ms", "get.alpha");
    REQUIRE_MESSAGE(a.kind == HandlerOutcome::Kind::Text, describe(a));
    CHECK_EQ(a.body, "a");
}

TEST_CASE("ScriptHost: problems found at the top level are compile errors") {
    SUBCASE("a runtime error") {
        Scripts s;
        s.write("pages/t.ms", "x = 1\ny = undefinedThing + 1\n");
        s.compile();
        CHECK_FALSE(s.compiled.bundle);
        REQUIRE_FALSE(s.compiled.diagnostics.empty());
        CHECK_EQ(s.compiled.diagnostics[0].line, 2);
    }
    SUBCASE("render that isn't a function") {
        Scripts s;
        s.write("pages/t.ms", "render = 42\n");
        s.compile();
        CHECK(contains(s.diagnostics(), "render must be a function"));
    }
    SUBCASE("get replaced, or holding a non-function") {
        Scripts s;
        s.write("pages/a.ms", "get = 3\n");
        s.write("pages/b.ms", "post.x = 3\n");
        s.compile();
        CHECK(contains(s.diagnostics(), "get must stay a map"));
        CHECK(contains(s.diagnostics(), "post.x must be a function"));
    }
    SUBCASE("an endless top level") {
        Scripts s;
        s.write("pages/t.ms", "while true\nend while\n");
        s.compile();
        CHECK(contains(s.diagnostics(), "budget"));
    }
    SUBCASE("waiting at the top level") {
        Scripts s;
        s.write("pages/t.ms", "wait 0.01\n");
        s.compile();
        CHECK(contains(s.diagnostics(), "top level"));
    }
}

TEST_CASE("ScriptHost: render fills fields from a map") {
    Scripts s;
    HandlerOutcome o = s.render(
        "render = function(req)\n"
        "  return {\"name\": \"<Ada>\", \"n\": 3, \"half\": 0.5, \"none\": null}\n"
        "end function\n",
        {}, "<!DOCTYPE html><p>{{name}}|{{n}}|{{half}}|{{none}}</p>");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Render, describe(o));
    CHECK_EQ(o.body, "<!DOCTYPE html><p>&lt;Ada&gt;|3|0.5|</p>");
    CHECK(o.warnings.empty());
}

TEST_CASE("ScriptHost: render fields must be strings, numbers, or null") {
    Scripts s;
    HandlerOutcome o = s.render("render = function(req)\n  return {\"xs\": [1, 2]}\nend function\n", {},
                                "<!DOCTYPE html>\n<p>{{xs}}</p>");
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK(contains(o.error.message, "{{xs}} is a list"));
    CHECK_EQ(o.error.file, "code/pages/t.html");
    CHECK_EQ(o.error.line, 2);
}

TEST_CASE("ScriptHost: each kind of return value") {
    Scripts s;
    s.write("pages/r.ms",
            "get.text = function(req)\n  return \"hello\"\nend function\n"
            "get.none = function(req)\n  return null\nend function\n"
            "get.go = function(req)\n  return redirect(\"/thanks?x=1\")\nend function\n"
            "get.data = function(req)\n  return json({\"a\": [1, \"two\", null], \"b\": \"</script>\"})\nend function\n"
            "get.gone = function(req)\n  return status(410, \"gone\")\nend function\n"
            "get.teapot = function(req)\n  return status(418, json([1]))\nend function\n"
            "get.empty = function(req)\n  return status(404)\nend function\n"
            "get.oops = function(req)\n  return err(\"no such entry\")\nend function\n"
            "get.map = function(req)\n  return {\"a\": 1}\nend function\n"
            "get.num = function(req)\n  return 42\nend function\n"
            "get.order = function(req)\n  m = {}\n  m.zeta = 1\n  m.alpha = {\"y\": 2, \"x\": 3}\n  m.mid = 4\n"
            "  return json(m)\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());

    HandlerOutcome o = s.call("pages/r.ms", "get.text");
    CHECK(o.kind == HandlerOutcome::Kind::Text);
    CHECK_EQ(o.body, "hello");

    CHECK(s.call("pages/r.ms", "get.none").kind == HandlerOutcome::Kind::NoContent);

    o = s.call("pages/r.ms", "get.go");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Redirect, describe(o));
    CHECK_EQ(o.location, "/thanks?x=1");

    o = s.call("pages/r.ms", "get.data");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Json, describe(o));
    CHECK_EQ(o.body, "{\"a\":[1,\"two\",null],\"b\":\"\\u003c/script\\u003e\"}");

    o = s.call("pages/r.ms", "get.gone");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Status, describe(o));
    CHECK_EQ(o.status, 410);
    CHECK_EQ(o.body, "gone");
    CHECK(contains(o.contentType, "text/plain"));

    o = s.call("pages/r.ms", "get.teapot");
    CHECK_EQ(o.status, 418);
    CHECK_EQ(o.body, "[1]");
    CHECK_EQ(o.contentType, "application/json");

    o = s.call("pages/r.ms", "get.empty");
    CHECK_EQ(o.status, 404);
    CHECK(o.body.empty());

    o = s.call("pages/r.ms", "get.oops");
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK_EQ(o.error.message, "no such entry");
    CHECK_EQ(o.error.file, "code/pages/r.ms");

    o = s.call("pages/r.ms", "get.map");
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK(contains(o.error.message, "only render can"));

    o = s.call("pages/r.ms", "get.num");
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK(contains(o.error.message, "returned a number"));

    // Maps keep the script's insertion order on the way out (M11.2).
    o = s.call("pages/r.ms", "get.order");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Json, describe(o));
    CHECK_EQ(o.body, "{\"zeta\":1,\"alpha\":{\"y\":2,\"x\":3},\"mid\":4}");
}

TEST_CASE("ScriptHost: redirect, json and status refuse bad arguments") {
    Scripts s;
    s.write("pages/r.ms",
            "get.js = function(req)\n  return redirect(\"javascript:alert(1)\")\nend function\n"
            "get.slashes = function(req)\n  return redirect(\"//evil.example/\")\nend function\n"
            "get.backslash = function(req)\n  return redirect(\"/\\\\evil.example\")\nend function\n"
            "get.crlf = function(req)\n  return redirect(\"/a\" + char(13) + char(10) + \"Set-Cookie: x\")\nend function\n"
            "get.abs = function(req)\n  return redirect(\"https://example.com/x\")\nend function\n"
            "get.rel = function(req)\n  return redirect(\"other?a=1\")\nend function\n"
            "get.fn = function(req)\n  return json({\"f\": @print})\nend function\n"
            "get.cycle = function(req)\n  m = {}\n  m.me = m\n  return json(m)\nend function\n"
            "get.code = function(req)\n  return status(99)\nend function\n"
            "get.body = function(req)\n  return status(200, [1])\nend function\n"
            "get.forged = function(req)\n  return {\"__isa\": null, \"location\": \"/x\"}\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    for (const char* bad : {"get.js", "get.slashes", "get.backslash", "get.crlf", "get.fn", "get.cycle", "get.code",
                            "get.body", "get.forged"}) {
        CAPTURE(std::string(bad));
        CHECK(s.call("pages/r.ms", bad).kind == HandlerOutcome::Kind::Error);
    }
    CHECK_EQ(s.call("pages/r.ms", "get.abs").location, "https://example.com/x");
    CHECK_EQ(s.call("pages/r.ms", "get.rel").location, "other?a=1");
}

TEST_CASE("ScriptHost: req carries the request, and is frozen") {
    Scripts s;
    s.write("pages/q.ms",
            "get.echo = function(req)\n"
            "  return json([req.method, req.path, req.query.q, req.headers[\"user-agent\"], req.form.who])\n"
            "end function\n"
            "get.modify = function(req)\n  req.method = \"POST\"\n  return \"changed\"\nend function\n"
            "get.deep = function(req)\n  req.query.q = \"x\"\n  return \"changed\"\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());

    RequestFacts r;
    r.method = "GET";
    r.path = "/q/echo";
    r.query = {{"q", "caf\xC3\xA9"}, {"q", "second"}};
    r.headers = {{"user-agent", "test"}};
    r.form = {{"who", std::string("a\0b", 3)}};   // MS2 strings can't hold NUL
    HandlerOutcome o = s.call("pages/q.ms", "get.echo", r);
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Json, describe(o));
    CHECK_EQ(o.body, "[\"GET\",\"/q/echo\",\"caf\xC3\xA9\",\"test\",\"a\xEF\xBF\xBD" "b\"]");

    o = s.call("pages/q.ms", "get.modify", r);
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK(contains(o.error.message, "frozen"));
    o = s.call("pages/q.ms", "get.deep", r);
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK(contains(o.error.message, "frozen"));
}

TEST_CASE("ScriptHost: runtime errors carry file and line") {
    Scripts s;
    HandlerOutcome o = s.render("render = function(req)\n  x = 1\n  return nosuch.thing\nend function\n");
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK_EQ(o.error.file, "code/pages/t.ms");
    CHECK_EQ(o.error.line, 3);
}

TEST_CASE("ScriptHost: each request starts fresh") {
    Scripts s;
    s.write("pages/c.ms",
            "count = 0\n"
            "get.bump = function(req)\n  globals.count = count + 1\n  return str(count)\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    CHECK_EQ(s.call("pages/c.ms", "get.bump").body, "1");
    CHECK_EQ(s.call("pages/c.ms", "get.bump").body, "1");
}

TEST_CASE("ScriptHost: a request's changes to built-in types are its own") {
    // Each run has its own copies of string, list and the rest (MS2 #37), so
    // a method one request adds is gone for the next.
    Scripts s;
    s.write("pages/e.ms",
            "get.patch = function(req)\n  string.shout = function\n    return self.upper + \"!\"\n  end function\n"
            "  list.evil = 1\n  return \"hi\".shout + [].evil\nend function\n"
            "get.use = function(req)\n  return str([\"hi\".upper, string.hasIndex(\"shout\"), list.hasIndex(\"evil\")])\n"
            "end function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    HandlerOutcome o = s.call("pages/e.ms", "get.patch");
    CHECK_MESSAGE(o.body == "HI!1", describe(o));
    o = s.call("pages/e.ms", "get.use");
    CHECK_MESSAGE(o.body == "[\"HI\", 0, 0]", describe(o));

    // Made in an imported file, as the user guide suggests.
    s.write("lib/shouting.ms", "string.shout = function\n  return self.upper + \"!\"\nend function\n");
    s.write("pages/i.ms", "get.x = function(req)\n  import \"shouting\"\n  return \"hi\".shout\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    o = s.call("pages/i.ms", "get.x");
    CHECK_MESSAGE(o.body == "HI!", describe(o));
}

TEST_CASE("ScriptHost: built-ins that don't belong in a request are disabled") {
    Scripts s;
    s.write("pages/d.ms",
            "get.input = function(req)\n  return input(\"?\")\nend function\n"
            "get.reset = function(req)\n  reset\n  return \"reset\"\nend function\n"
            "get.gc = function(req)\n  gc.collect\n  return \"collected\"\nend function\n"
            "get.history = function(req)\n  return _in\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    for (const char* h : {"get.input", "get.reset", "get.gc", "get.history"}) {
        CAPTURE(std::string(h));
        HandlerOutcome o = s.call("pages/d.ms", h);
        CHECK(o.kind == HandlerOutcome::Kind::Error);
        CHECK(contains(o.error.message, "isn't available in Fourfold"));
    }
}

TEST_CASE("ScriptHost: import loads only from code/lib/") {
    Scripts s;
    s.write("lib/util.ms", "double = function(x)\n  return x * 2\nend function\nname = \"util\"\n");
    s.write("lib/sub/deep.ms", "x = 1\n");
    s.write("pages/i.ms",
            "import \"util\"\n"
            "get.ok = function(req)\n  return str(util.double(21)) + \" \" + util.name\nend function\n"
            "get.again = function(req)\n  import \"util\"\n  return str(util.double(2))\nend function\n"
            "get.missing = function(req)\n  import \"nope\"\n  return \"imported\"\nend function\n"
            "get.dots = function(req)\n  import \"../pages/i\"\n  return \"imported\"\nend function\n"
            "get.slash = function(req)\n  import \"sub/deep\"\n  return \"imported\"\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    HandlerOutcome o = s.call("pages/i.ms", "get.ok");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Text, describe(o));
    CHECK_EQ(o.body, "42 util");
    CHECK_EQ(s.call("pages/i.ms", "get.again").body, "4");
    for (const char* h : {"get.missing", "get.dots", "get.slash"}) {
        CAPTURE(std::string(h));
        CHECK(s.call("pages/i.ms", h).kind == HandlerOutcome::Kind::Error);
    }
}

TEST_CASE("ScriptHost: print goes to the host's output, with the file") {
    Scripts s;
    HandlerOutcome o = s.render("print \"top\"\nrender = function(req)\n  print \"hi\"\n  return {}\nend function\n");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Render, describe(o));
    std::lock_guard<std::mutex> lock(s.printedMutex);
    CHECK(std::find(s.printed.begin(), s.printed.end(), "code/pages/t.ms: hi") != s.printed.end());
}

// --- Budgets (R3) ---

TEST_CASE("ScriptHost: an endless loop ends in an error, while other requests are served") {
    Scripts s;
    s.write("pages/b.ms",
            "get.forever = function(req)\n  while true\n  end while\nend function\n"
            "get.quick = function(req)\n  return \"quick\"\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    auto forever = s.start("pages/b.ms", "get.forever");
    auto t0 = SteadyClock::now();
    HandlerOutcome quick = s.call("pages/b.ms", "get.quick");
    auto quickTime = SteadyClock::now() - t0;
    CHECK_EQ(quick.body, "quick");
    CHECK(quickTime < std::chrono::milliseconds(500));
    REQUIRE(forever.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    HandlerOutcome o = forever.get();
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK(contains(o.error.message, "instructions"));
}

TEST_CASE("ScriptHost: deep recursion and huge allocations end in errors") {
    Scripts s;
    s.write("pages/b.ms",
            "f = function(n)\n  return f(n + 1)\nend function\n"
            "get.recurse = function(req)\n  return f(0)\nend function\n"
            "get.bigString = function(req)\n  return \"a\" * 1e9\nend function\n"
            "get.bigList = function(req)\n  return [0] * 1e9\nend function\n"
            "get.growing = function(req)\n  s = \"ab\"\n  while true\n    s = s + s\n  end while\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    HandlerOutcome o = s.call("pages/b.ms", "get.recurse");
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK(contains(o.error.message, "overflow"));
    for (const char* h : {"get.bigString", "get.bigList", "get.growing"}) {
        CAPTURE(std::string(h));
        o = s.call("pages/b.ms", h);
        CHECK_MESSAGE(o.kind == HandlerOutcome::Kind::Error, describe(o));
    }
}

TEST_CASE("ScriptHost: the wall-clock budget includes time parked") {
    ScriptHostOptions options = Scripts::testOptions();
    options.budget.wallClock = std::chrono::milliseconds(200);
    Scripts s(options);
    HandlerOutcome o = s.render("render = function(req)\n  wait 5\n  return {}\nend function\n");
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK(contains(o.error.message, "time budget"));
}

TEST_CASE("ScriptHost: a run is charged the instructions it ran, not whole slices") {
    // 100 waits end 100 slices early; charged whole slices, that would be
    // 1,000,000 instructions (M11.3).
    ScriptHostOptions options = Scripts::testOptions();
    options.budget.instructions = 50'000;
    Scripts s(options);
    HandlerOutcome o = s.render(
        "render = function(req)\n  for i in range(1, 100)\n    wait 0.001\n  end for\n  return {}\nend function\n");
    CHECK_MESSAGE(o.kind != HandlerOutcome::Kind::Error, describe(o));
}

TEST_CASE("ScriptHost: a slice of expensive built-in calls gives up the thread on time") {
    // Each instruction here is a long sort, so a slice of 10,000 of them
    // would hold the thread for minutes without the slice's time limit.
    Scripts s;
    s.write("pages/b.ms",
            "get.sorts = function(req)\n  l = range(1, 300000)\n  while true\n    l.shuffle\n    l.sort\n"
            "  end while\nend function\n"
            "get.quick = function(req)\n  return \"quick\"\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    auto sorts = s.start("pages/b.ms", "get.sorts");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    auto t0 = SteadyClock::now();
    CHECK_EQ(s.call("pages/b.ms", "get.quick").body, "quick");
    CHECK(SteadyClock::now() - t0 < std::chrono::milliseconds(500));
    // It ends at its wall-clock budget (3 s), not long after.
    REQUIRE(sorts.wait_for(std::chrono::seconds(6)) == std::future_status::ready);
    HandlerOutcome o = sorts.get();
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK(contains(o.error.message, "time budget"));
}

TEST_CASE("ScriptHost: a run that keeps too much memory ends in an error, while other requests are served") {
    ScriptHostOptions options = Scripts::testOptions();
    options.budget.memoryBytes = 8 * 1024 * 1024;
    Scripts s(options);
    s.write("pages/m.ms",
            "get.hog = function(req)\n  keep = []\n  while true\n    keep.push \"x\" * 100000 + len(keep)\n"
            "  end while\nend function\n"
            "get.churn = function(req)\n  for i in range(1, 1000)\n    s = \"x\" * 100000 + i\n  end for\n"
            "  return \"ok\"\nend function\n"
            "get.quick = function(req)\n  return \"quick\"\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    auto hog = s.start("pages/m.ms", "get.hog");
    CHECK_EQ(s.call("pages/m.ms", "get.quick").body, "quick");
    REQUIRE(hog.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    HandlerOutcome o = hog.get();
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK_MESSAGE(contains(o.error.message, "memory budget (8 MB)"), o.error.message);
    // About 100 MB of garbage, but never more than one string kept: fine.
    o = s.call("pages/m.ms", "get.churn");
    CHECK_MESSAGE(o.body == "ok", describe(o));
}

TEST_CASE("ScriptHost: the memory limit holds in each phase of a run") {
    // The top level runs, then vm.Reset starts the handler; the limit must
    // survive that.
    ScriptHostOptions options = Scripts::testOptions();
    options.budget.memoryBytes = 8 * 1024 * 1024;
    Scripts s(options);
    HandlerOutcome o = s.render(
        "render = function(req)\n  keep = []\n  while true\n    keep.push \"x\" * 100000 + len(keep)\n"
        "  end while\nend function\n");
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK_MESSAGE(contains(o.error.message, "memory budget"), o.error.message);
}

// --- Parking (R2) ---

TEST_CASE("ScriptHost: wait parks the VM instead of blocking the thread") {
    Scripts s;
    s.write("pages/w.ms",
            "get.nap = function(req)\n  t = time\n  wait 0.2\n  return str(time - t >= 0.19)\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    const int kRuns = 200;
    std::vector<std::future<HandlerOutcome>> runs;
    auto t0 = SteadyClock::now();
    for (int i = 0; i < kRuns; i++) runs.push_back(s.start("pages/w.ms", "get.nap"));
    for (auto& f : runs) {
        REQUIRE(f.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
        HandlerOutcome o = f.get();
        CHECK_EQ(o.body, "1");
    }
    // 200 naps of 0.2 s, overlapping: far less than 40 s.
    CHECK(SteadyClock::now() - t0 < std::chrono::seconds(2));
}

TEST_CASE("ScriptHost: many VMs parked on the worker pool, and the thread stays responsive") {
    ScriptHostOptions options = Scripts::testOptions();
    options.workerThreads = 250;
    options.budget.wallClock = std::chrono::seconds(20);
    Scripts s(options);
    // Each waits 0.5 s: much longer than the script thread takes to start
    // all 1,000 (about 0.4 s in a debug build), so they're still parked
    // when it's done.
    s.write("pages/p.ms",
            "get.slow = function(req)\n  return _testSlowWork(500, \"done\")\nend function\n"
            "get.quick = function(req)\n  return \"quick\"\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    const int kParked = 1000;
    std::vector<std::future<HandlerOutcome>> slow;
    for (int i = 0; i < kParked; i++) slow.push_back(s.start("pages/p.ms", "get.slow"));

    // Wait until they're parked, then time a quick request among them.
    for (int tries = 0; tries < 200 && s.host->stats(false).parkedRuns < 100; tries++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(s.host->stats(false).parkedRuns >= 100);
    auto t0 = SteadyClock::now();
    CHECK_EQ(s.call("pages/p.ms", "get.quick").body, "quick");
    CHECK(SteadyClock::now() - t0 < std::chrono::milliseconds(200));

    for (auto& f : slow) {
        REQUIRE(f.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        CHECK_EQ(f.get().body, "done");
    }
    CHECK_EQ(s.host->stats(false).activeRuns, 0u);
}

TEST_CASE("ScriptHost: an intrinsic can wait, then call back into script, nested") {
    Scripts s;
    s.write("pages/cb.ms",
            "get.once = function(req)\n"
            "  return str(_testWithValue(20, function(x)\n    return x + 1\n  end function))\n"
            "end function\n"
            "get.nested = function(req)\n"
            "  inner = function(y)\n    return y * 10\n  end function\n"
            "  wrap = function(x)\n    return _testWithValue(x + 1, @inner) + _testSlowWork(10, 5)\n  end function\n"
            "  return str(_testWithValue(1, @wrap))\n"
            "end function\n"
            "get.closure = function(req)\n"
            "  base = 100\n"
            "  return str(_testWithValue(1, function(x)\n    return x + base\n  end function))\n"
            "end function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    HandlerOutcome o = s.call("pages/cb.ms", "get.once");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Text, describe(o));
    CHECK_EQ(o.body, "21");
    o = s.call("pages/cb.ms", "get.nested");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Text, describe(o));
    CHECK_EQ(o.body, "25");   // inner(2) = 20, plus 5
    o = s.call("pages/cb.ms", "get.closure");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Text, describe(o));
    CHECK_EQ(o.body, "101");
}

TEST_CASE("ScriptHost: test intrinsics are off unless asked for") {
    ScriptHostOptions options = Scripts::testOptions();
    options.testIntrinsics = false;
    Scripts s(options);
    HandlerOutcome o = s.render("render = function(req)\n  return _testSlowWork(1, 2)\nend function\n");
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK(contains(o.error.message, "_testSlowWork"));   // an unknown identifier
}

// --- Memory ---

TEST_CASE("ScriptHost: runs leave nothing behind") {
    Scripts s;
    s.write("pages/m.ms",
            "helper = function(x)\n  return x\nend function\n"
            "render = function(req)\n  junk = []\n  for i in range(100)\n    junk.push({\"i\": i})\n  end for\n"
            "  return {\"n\": helper(junk.len)}\nend function\n"
            "get.err = function(req)\n  junk = [{}, {}]\n  return nosuch\nend function\n"
            "get.park = function(req)\n  junk = [{}, {}]\n  return _testSlowWork(1, \"ok\")\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    s.call("pages/m.ms", "render");   // warm up (e.g. lazily built intrinsics)
    ScriptHost::Stats before = s.host->stats();
    for (int i = 0; i < 300; i++) {
        s.call("pages/m.ms", "render");
        s.call("pages/m.ms", "get.err");
        s.call("pages/m.ms", "get.park");
    }
    ScriptHost::Stats after = s.host->stats();
    CHECK(after.liveMaps <= before.liveMaps + 5);
    CHECK(after.liveLists <= before.liveLists + 5);
    CHECK(after.liveFunctions <= before.liveFunctions + 5);
}

TEST_CASE("ScriptHost: a compiled app keeps its bytecode alive until released") {
    Scripts s;
    HandlerOutcome o = s.render(
        "big = \"" + std::string(200, 'x') + "\"\n"
        "render = function(req)\n  return {\"len\": big.len}\nend function\n",
        {}, "<!DOCTYPE html>{{len}}");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Render, describe(o));
    s.host->stats();   // a full collection
    o = s.call("pages/t.ms", "render");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Render, describe(o));
    CHECK_EQ(o.body, "<!DOCTYPE html>200");

    int functionsWithApp = s.host->stats().liveFunctions;
    s.app.reset();
    s.compiled = {};
    int functionsWithout = s.host->stats().liveFunctions;
    CHECK(functionsWithout < functionsWithApp);
}

TEST_CASE("ScriptHost: requests are served while a long compile runs") {
    Scripts s;
    s.write("pages/q.ms", "get.quick = function(req)\n  return \"quick\"\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());

    // Many pages whose top levels each take a while.
    for (int i = 0; i < 20; i++) {
        s.write("pages/slow" + std::to_string(i) + ".ms",
                "n = 0\nfor i in range(30000)\n  n = n + i\nend for\n"
                "render = function(req)\n  return {\"n\": n}\nend function\n");
    }
    std::vector<CodeFile> pages, libs;
    s.readFiles(pages, libs);
    auto t0 = SteadyClock::now();
    auto compiling = std::async(std::launch::async, [&] { return s.host->compileScripts(pages, libs); });
    SteadyClock::duration worst{};
    int served = 0;
    while (compiling.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
        auto start = SteadyClock::now();
        HandlerOutcome o = s.call("pages/q.ms", "get.quick");
        worst = std::max(worst, SteadyClock::now() - start);
        CHECK_EQ(o.body, "quick");
        served++;
    }
    auto compileTime = SteadyClock::now() - t0;
    CompiledScripts result = compiling.get();
    CHECK_MESSAGE(result.bundle, "compile failed");
    CHECK_EQ(result.pages.size(), 21u);
    MESSAGE("compile took ", std::chrono::duration_cast<std::chrono::milliseconds>(compileTime).count(),
            " ms; ", served, " requests served meanwhile, the slowest in ",
            std::chrono::duration_cast<std::chrono::microseconds>(worst).count(), " us");
    CHECK(served > 5);
    CHECK(worst < compileTime / 4);
    CHECK(worst < std::chrono::milliseconds(100));
}

TEST_CASE("ScriptHost: bundles are counted until released") {
    Scripts s;
    int before = s.host->stats().liveBundles;
    HandlerOutcome o = s.render("render = function(req)\n  return {}\nend function\n");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Render, describe(o));
    CHECK_EQ(s.host->stats().liveBundles, before + 1);
    s.app.reset();
    s.compiled = {};
    CHECK_EQ(s.host->stats().liveBundles, before);
}

// --- HTML from code: frag, markdown, unsafeHTML (M4) ---

namespace {

// Runs get.x in pages/h.ms, with these fragments in code/frags/.
HandlerOutcome callWithFrags(Scripts& s, const std::string& body,
                             const std::vector<std::pair<std::string, std::string>>& frags,
                             RequestFacts request = {}, RenderOptions options = {}) {
    for (const auto& [name, text] : frags) s.write("frags/" + name + ".html", text);
    s.write("pages/h.ms", "get.x = function(req)\n" + body + "\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    return s.call("pages/h.ms", "get.x", std::move(request), std::move(options));
}

}  // namespace

TEST_CASE("ScriptHost: frag renders a fragment") {
    Scripts s;
    std::vector<std::pair<std::string, std::string>> frags = {{"entry", "<li>{{who}}</li>"},
                                                              {"empty", "<hr>"}};
    HandlerOutcome o = callWithFrags(s, "return frag(\"entry\", {\"who\": \"<b>Ann</b>\"})", frags);
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Fragment, describe(o));
    CHECK_EQ(o.body, "<li>&lt;b&gt;Ann&lt;/b&gt;</li>");
    CHECK_FALSE(o.hasScript);

    o = s.call("pages/h.ms", "get.x");   // same again
    CHECK_EQ(o.body, "<li>&lt;b&gt;Ann&lt;/b&gt;</li>");

    s.write("pages/h.ms", "get.x = function(req)\n  return frag(\"entry\", [{\"who\": 1}, {\"who\": \"b\"}, null])\n"
                          "end function\n");
    s.compile();
    o = s.call("pages/h.ms", "get.x");
    CHECK_EQ(o.body, "<li>1</li><li>b</li><li></li>");

    s.write("pages/h.ms", "get.x = function(req)\n  return frag(\"empty\")\nend function\n");
    s.compile();
    CHECK_EQ(s.call("pages/h.ms", "get.x").body, "<hr>");
}

TEST_CASE("ScriptHost: frag's errors") {
    Scripts s;
    std::vector<std::pair<std::string, std::string>> frags = {{"entry", "<li>{{who}}</li>"}};
    struct Case {
        const char* code;
        const char* message;
    };
    const Case cases[] = {
        {"return frag(\"nope\")", "there's no code/frags/nope.html"},
        {"return frag(42)", "frag needs a fragment's name"},
        {"return frag(\"entry\", \"text\")", "the value must be a map of fields"},
        {"return frag(\"entry\", [{\"who\": 1}, \"x\"])", "item 1 isn't a map"},
        {"return frag(\"entry\", {\"who\": [1]})", "{{who}} is a list"},
    };
    for (const Case& c : cases) {
        INFO(c.code);
        HandlerOutcome o = callWithFrags(s, std::string("  ") + c.code, frags);
        REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Error, describe(o));
        CHECK_MESSAGE(contains(o.error.message, c.message), o.error.message);
        CHECK_EQ(o.error.file, "code/pages/h.ms");
    }
}

TEST_CASE("ScriptHost: Markdown fragments have fields") {
    Scripts s;
    s.write("frags/intro.md", "Hi, *{{name}}*!");
    s.write("pages/h.ms", "get.x = function(req)\n  return frag(\"intro\", {\"name\": \"<Ann>\"})\nend function\n"
                          "get.y = function(req)\n  return frag(\"intro\", [{\"name\": \"a\"}, {\"name\": \"b\"}])\n"
                          "end function\n");
    s.compile();
    HandlerOutcome o = s.call("pages/h.ms", "get.x");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Fragment, describe(o));
    CHECK_EQ(o.body, "<div class=\"markdown\">\n<p>Hi, <em>&lt;Ann&gt;</em>!</p>\n</div>\n");
    CHECK_EQ(s.call("pages/h.ms", "get.y").body,
             "<div class=\"markdown\">\n<p>Hi, <em>a</em>!</p>\n</div>\n<div class=\"markdown\">\n<p>Hi, <em>b</em>!</p>\n</div>\n");
    // Asked for as Markdown (a Markdown page's /x.md), a Markdown value is Markdown.
    RenderOptions md;
    md.format = OutputFormat::Markdown;
    o = s.call("pages/h.ms", "get.y", {}, md);
    CHECK_EQ(o.body, "Hi, *a*!\n\nHi, *b*!\n");
    CHECK_EQ(o.contentType, kMarkdownContentType);
}

TEST_CASE("ScriptHost: rendered HTML goes into a page's fields") {
    Scripts s;
    s.write("frags/entry.html", "<li>{{who}}</li>");
    RenderOptions options;
    options.nonce = "N0nce";
    s.write("pages/t.ms", "render = function(req)\n"
                          "  return {\"list\": frag(\"entry\", [{\"who\": \"a\"}]), \"md\": markdown(\"*hi*\"), "
                          "\"raw\": unsafeHTML(\"<i>raw</i>\"), \"cfg\": {\"a\": [1, \"</script>\"]}}\n"
                          "end function\n");
    s.write("pages/t.html", "<!DOCTYPE html><html><head></head><body><ul>{{list}}</ul>{{md}}{{raw}}"
                            "<script>go({{cfg}})</script></body></html>");
    s.compile();
    options.markdownCss = "/m.css";
    HandlerOutcome o = s.call("pages/t.ms", "render", {}, options);
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Render, describe(o));
    CHECK_EQ(o.body,
             "<!DOCTYPE html><html><head><link rel=\"stylesheet\" href=\"/m.css\">\n</head><body><ul><li>a</li></ul>"
             "<div class=\"markdown limited\">\n<p><em>hi</em></p>\n</div>\n<i>raw</i>"
             "<script nonce=\"N0nce\">go({\"a\":[1,\"\\u003c\\u002fscript\\u003e\"]})</script></body></html>");
}

TEST_CASE("ScriptHost: only handles are HTML; nothing a script builds can pass for one") {
    Scripts s;
    const char* forgeries[] = {
        "{\"html\": \"<b>x</b>\"}",
        "{\"__isa\": {\"html\": \"<b>x</b>\"}}",
        "\"<b>x</b>\"",
    };
    for (const char* forged : forgeries) {
        INFO(forged);
        HandlerOutcome o = s.render(std::string("render = function(req)\n  return {\"x\": ") + forged +
                                        "}\nend function\n",
                                    {}, "<!DOCTYPE html>{{x}}");
        if (o.kind == HandlerOutcome::Kind::Render) {
            CHECK(o.body.find("<b>") == std::string::npos);
        } else {
            CHECK(contains(o.error.message, "is a map"));
        }
    }
    // A plain string returned is text/plain, never HTML.
    s.write("pages/h.ms", "get.x = function(req)\n  return \"<b>x</b>\"\nend function\n");
    s.compile();
    CHECK_EQ(s.call("pages/h.ms", "get.x").kind, HandlerOutcome::Kind::Text);
    // Html can't be turned into JSON, nor stored.
    s.write("pages/h.ms", "get.x = function(req)\n  return json({\"h\": markdown(\"x\")})\nend function\n");
    s.compile();
    HandlerOutcome o = s.call("pages/h.ms", "get.x");
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK(contains(o.error.message, "handle"));
}

TEST_CASE("ScriptHost: markdown()") {
    Scripts s;
    auto md = [&](const std::string& call) {
        s.write("pages/h.ms", "get.x = function(req)\n  return " + call + "\nend function\n");
        s.compile();
        return s.call("pages/h.ms", "get.x");
    };
    HandlerOutcome o = md("markdown(\"# Title\")");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Fragment, describe(o));
    CHECK_EQ(o.body, "<div class=\"markdown limited\">\n<p>Title</p>\n</div>\n");
    CHECK_EQ(md("markdown(\"# Title\", \"full\")").body, "<div class=\"markdown\">\n<h1 id=\"title\">Title</h1>\n</div>\n");
    CHECK_EQ(md("markdown(null)").body, "<div class=\"markdown limited\">\n</div>\n");
    CHECK(contains(md("markdown(\"x\", \"raw\")").error.message, "profile must be"));
    CHECK(contains(md("markdown(42)").error.message, "needs a string"));
    CHECK(contains(md("markdown(\"x\" * 300000)").error.message, "over the limit"));
}

TEST_CASE("ScriptHost: unsafeHTML() and fragments with scripts") {
    Scripts s;
    std::vector<std::pair<std::string, std::string>> frags = {{"js", "<script>x()</script>"}};
    HandlerOutcome o = callWithFrags(s, "  return unsafeHTML(\"<b>trusted</b>\")", frags);
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Fragment, describe(o));
    CHECK_EQ(o.body, "<b>trusted</b>");
    CHECK_FALSE(o.hasScript);
    CHECK(callWithFrags(s, "  return unsafeHTML(\"<SCRIPT>x()</script>\")", frags).hasScript);
    CHECK(callWithFrags(s, "  return frag(\"js\")", frags).hasScript);
    o = callWithFrags(s, "  return status(422, frag(\"js\"))", frags);
    CHECK_EQ(o.kind, HandlerOutcome::Kind::Status);
    CHECK(o.hasScript);
    CHECK_EQ(o.contentType, "text/html; charset=utf-8");
    CHECK(contains(callWithFrags(s, "  return unsafeHTML(1)", frags).error.message, "needs a string"));
}

TEST_CASE("ScriptHost: req.htmx") {
    Scripts s;
    RequestFacts htmx;
    htmx.headers = {{"hx-request", "true"}};
    std::vector<std::pair<std::string, std::string>> none;
    CHECK_EQ(callWithFrags(s, "  return str(req.htmx)", none, htmx).body, "1");
    CHECK_EQ(callWithFrags(s, "  return str(req.htmx)", none).body, "0");
}

TEST_CASE("ScriptHost: missing and unused fields are warned about") {
    Scripts s;
    s.write("frags/entry.html", "<li>{{who}} {{when}}</li>");
    s.write("pages/t.ms", "render = function(req)\n"
                          "  return {\"list\": frag(\"entry\", {\"who\": 1}), \"typo\": 2}\n"
                          "end function\n");
    s.write("pages/t.html", "<!DOCTYPE html>{{list}} {{title}}");
    s.compile();
    HandlerOutcome o = s.call("pages/t.ms", "render");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Render, describe(o));
    std::string all;
    for (const RenderWarning& w : o.warnings) all += w.file + ":" + std::to_string(w.line) + ": " + w.message + "\n";
    CHECK_MESSAGE(contains(all, "frags/entry.html:1: {{when}} wasn't given a value"), all);
    CHECK_MESSAGE(contains(all, "pages/t.html:1: {{title}} wasn't given a value"), all);
    CHECK_MESSAGE(contains(all, "\"typo\" was given a value"), all);
}

namespace {

// Users in memory, for the users module.
class MemoryUsers : public UserDirectory {
public:
    std::map<std::string, UserFacts> users;
    std::mutex mutex;

    Result<std::optional<UserFacts>> get(const std::string& id) override {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = users.find(id);
        return it == users.end() ? std::optional<UserFacts>() : std::optional<UserFacts>(it->second);
    }
    Result<std::optional<UserFacts>> findByEmail(const std::string& email) override {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& [id, u] : users) {
            if (u.email == email) return std::optional<UserFacts>(u);
        }
        return std::optional<UserFacts>();
    }
    Status grant(const std::string& id, const std::string& role) override {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = users.find(id);
        if (it == users.end()) return makeError(ErrorCode::NotFound, "no such user");
        auto& roles = it->second.roles;
        if (std::find(roles.begin(), roles.end(), role) == roles.end()) roles.push_back(role);
        std::sort(roles.begin(), roles.end());
        return {};
    }
    Status revoke(const std::string& id, const std::string& role) override {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = users.find(id);
        if (it == users.end()) return makeError(ErrorCode::NotFound, "no such user");
        auto& roles = it->second.roles;
        roles.erase(std::remove(roles.begin(), roles.end(), role), roles.end());
        return {};
    }
};

CodeFile codeFile(Scripts& s, const std::string& path) {
    auto folder = AppFolder::open(s.dir.path(), AppFolder::Missing::Create);
    REQUIRE(folder.ok());
    auto file = folder.value().codeTree().value().read(RelPath::parse(path).value());
    REQUIRE(file.ok());
    return file.value();
}

}  // namespace

TEST_CASE("DataEvaluator: a file's global, as data") {
    Scripts s;
    s.write("access.ms",
            "rules = {}\n"
            "rules[\"/admin\"] = \"admin\"\n"
            "rules[\"/forum/mod\"] = [\"admin\", \"moderator\"]\n"
            "for i in range(1, 3)\n  rules[\"/n\" + i] = \"login\"\nend for\n");
    EvaluatedData d = s.host->evaluate(codeFile(s, "access.ms"), "rules");
    REQUIRE_MESSAGE(!d.error, d.error->message);
    CHECK_EQ(toJson(d.value),
             "{\"/admin\":\"admin\",\"/forum/mod\":[\"admin\",\"moderator\"],\"/n1\":\"login\",\"/n2\":\"login\","
             "\"/n3\":\"login\"}");

    // Unset: null, for the caller to judge.
    s.write("empty.ms", "x = 1\n");
    d = s.host->evaluate(codeFile(s, "empty.ms"), "rules");
    CHECK_FALSE(d.error);
    CHECK(d.value.kind() == Datum::Kind::Null);
}

TEST_CASE("DataEvaluator: config files come from private/config/") {
    Scripts s;
    s.dir.write("private/config/app.ms", "config = {}\nconfig.domain = \"example.com\"\n");
    auto folder = AppFolder::open(s.dir.path(), AppFolder::Missing::Create);
    REQUIRE(folder.ok());
    auto file = folder.value().configDir().value().read("app.ms");
    REQUIRE(file.ok());
    EvaluatedData d = s.host->evaluate(*file.value(), "config");
    REQUIRE_MESSAGE(!d.error, d.error->message);
    CHECK_EQ(toJson(d.value), "{\"domain\":\"example.com\"}");

    s.dir.write("private/config/bad.ms", "config = {\n");
    d = s.host->evaluate(*folder.value().configDir().value().read("bad.ms").value(), "config");
    REQUIRE(d.error);
    CHECK_EQ(d.error->file, "private/config/bad.ms");
}

TEST_CASE("DataEvaluator: a restricted VM") {
    Scripts s;
    auto check = [&](const std::string& source, const std::string& expected) {
        CAPTURE(source);
        s.write("t.ms", source);
        EvaluatedData d = s.host->evaluate(codeFile(s, "t.ms"), "x");
        REQUIRE(d.error);
        CHECK_MESSAGE(contains(d.error->message, expected), d.error->message);
    };
    check("x = data.get(\"secrets\")\n", "can't be used");
    check("x = file.readLines(\"a.txt\")\n", "can't be used");
    check("dropbox.write \"a\", \"b\"\nx = 1\n", "can't be used");
    check("users.grant \"u\", \"admin\"\nx = 1\n", "can't be used");
    // import and wait aren't there at all (MS2 #38).
    check("import \"util\"\nx = 1\n", "Undefined Identifier: 'import'");
    check("wait 1\nx = 1\n", "Undefined Identifier: 'wait'");
    check("x = 1\nwhile true\n  x = x + 1\nend while\n", "budget");
    check("x = @print\n", "function");
    check("x = new RawData\n", "RawData");
    check("x = undefinedThing\n", "Undefined");
    // get and post aren't there: it isn't a page.
    check("x = get\n", "Undefined");
}

TEST_CASE("ScriptHost: access = is read at compile time") {
    {
        Scripts s;
        s.write("pages/a.ms", "access = \"login\"\nget.x = function\n  return \"x\"\nend function\n");
        s.write("pages/b.ms", "access = [\"admin\", \"moderator\"]\nget.x = function\n  return access\nend function\n");
        s.write("pages/c.ms", "get.x = function\n  return \"x\"\nend function\n");
        s.compile();
        REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
        const auto& pages = s.compiled.pages;
        REQUIRE(pages.at(RelPath::parse("pages/a.ms").value()).access);
        CHECK_EQ(toJson(*pages.at(RelPath::parse("pages/a.ms").value()).access), "\"login\"");
        CHECK_EQ(toJson(*pages.at(RelPath::parse("pages/b.ms").value()).access), "[\"admin\",\"moderator\"]");
        CHECK_FALSE(pages.at(RelPath::parse("pages/c.ms").value()).access);
    }
    Scripts t;
    t.write("pages/bad.ms", "access = @print\n");
    t.compile();
    CHECK_FALSE(t.compiled.bundle);
    CHECK(contains(t.diagnostics(), "access must be"));
}

TEST_CASE("ScriptHost: req.user") {
    Scripts s;
    s.write("pages/u.ms",
            "get.who = function(req)\n"
            "  if req.user == null then return \"nobody\"\n"
            "  return req.user.name + \" \" + req.user.email + \" \" + req.user.roles.join(\",\")\n"
            "end function\n"
            "get.change = function(req)\n  req.user.roles.push \"admin\"\n  return \"changed\"\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());
    HandlerOutcome o = s.call("pages/u.ms", "get.who");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Text, describe(o));
    CHECK_EQ(o.body, "nobody");

    RequestFacts r;
    r.user = UserFacts{"u1", "Ann", "ann@example.com", {"admin", "editor"}};
    o = s.call("pages/u.ms", "get.who", r);
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Text, describe(o));
    CHECK_EQ(o.body, "Ann ann@example.com admin,editor");
    o = s.call("pages/u.ms", "get.change", r);
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK(contains(o.error.message, "frozen"));
}

TEST_CASE("ScriptHost: the users module") {
    Scripts s;
    MemoryUsers users;
    users.users["u1"] = UserFacts{"u1", "Ann", "ann@example.com", {}};
    s.write("pages/u.ms",
            "get.grant = function\n"
            "  users.grant \"u1\", \"moderator\"\n"
            "  u = users.find(\"ann@example.com\")\n"
            "  return u.id + \":\" + u.roles.join(\",\")\n"
            "end function\n"
            "get.revoke = function\n"
            "  users.revoke \"u1\", \"moderator\"\n"
            "  return users.get(\"u1\").roles.len + \" \" + (users.get(\"nobody\") == null)\n"
            "end function\n"
            "get.badRole = function\n  return users.grant(\"u1\", \"login\")\nend function\n"
            "get.noUser = function\n  return users.grant(\"nobody\", \"x\")\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());

    HandlerOutcome o = s.call("pages/u.ms", "get.grant");
    CHECK_MESSAGE(o.kind == HandlerOutcome::Kind::Error, describe(o));   // no directory given
    CHECK(contains(o.error.message, "isn't available"));

    s.users = &users;
    o = s.call("pages/u.ms", "get.grant");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Text, describe(o));
    CHECK_EQ(o.body, "u1:moderator");
    o = s.call("pages/u.ms", "get.revoke");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Text, describe(o));
    CHECK_EQ(o.body, "0 1");
    o = s.call("pages/u.ms", "get.badRole");
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK(contains(o.error.message, "role name"));
    o = s.call("pages/u.ms", "get.noUser");
    REQUIRE(o.kind == HandlerOutcome::Kind::Error);
    CHECK(contains(o.error.message, "no such user"));
}

TEST_CASE("ScriptHost: render fills a Markdown page, in the request's format") {
    Scripts s;
    s.write("pages/m.md", "# Hi, {{name}}\n\n{{body}}\n\nFormat: {{format}}.\n");
    s.write("pages/m.ms", "render = function(req)\n"
                          "  return {\"name\": \"<Ann>\", \"body\": markdown(\"# x\" + char(10) + \"*y*\"), "
                          "\"format\": req.format}\n"
                          "end function\n");
    s.compile();
    RequestFacts request;
    HandlerOutcome o = s.call("pages/m.ms", "render", request);
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Render, describe(o));
    CHECK_EQ(o.contentType, "");
    // No layout here (the app has none): the built-in page.
    CHECK(contains(o.body, "<title>Hi, &lt;Ann&gt;</title>"));
    CHECK(contains(o.body, "<h1 id=\"hi-\">Hi, &lt;Ann&gt;</h1>\n<div class=\"markdown limited\">\n<p>x</p>\n"
                           "<p><em>y</em></p>\n</div>\n<p>Format: html.</p>"));

    RenderOptions md;
    md.format = OutputFormat::Markdown;
    request.format = "markdown";
    o = s.call("pages/m.ms", "render", request, md);
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Render, describe(o));
    CHECK_EQ(o.contentType, kMarkdownContentType);
    CHECK_EQ(o.body, "# Hi, \\<Ann\\>\n\nx\n\n*y*\n\nFormat: markdown.\n");
}

TEST_CASE("ScriptHost: a Markdown page takes only Markdown") {
    Scripts s;
    s.write("frags/row.html", "<li>{{x}}</li>");
    s.write("pages/m.md", "{{rows}}\n");
    for (const char* rows : {"frag(\"row\", {\"x\": 1})", "unsafeHTML(\"<b>x</b>\")"}) {
        INFO(rows);
        s.write("pages/m.ms", std::string("render = function(req)\n  return {\"rows\": ") + rows + "}\nend function\n");
        s.compile();
        for (OutputFormat format : {OutputFormat::Html, OutputFormat::Markdown}) {
            RenderOptions options;
            options.format = format;
            HandlerOutcome o = s.call("pages/m.ms", "render", {}, options);
            REQUIRE(o.kind == HandlerOutcome::Kind::Error);
            CHECK_MESSAGE(contains(o.error.message, "which takes only Markdown"), o.error.message);
            CHECK_EQ(o.error.file, "code/pages/m.md");
        }
    }
}

TEST_CASE("ScriptHost: a fragment returned for /x.md is Markdown, if it is") {
    Scripts s;
    s.write("frags/e.md", "*{{x}}*");
    s.write("pages/h.ms", "get.a = function(req)\n  return frag(\"e\", {\"x\": 1})\nend function\n"
                          "get.b = function(req)\n  return markdown(\"**b**\")\nend function\n"
                          "get.c = function(req)\n  return frag(\"e\", [])\nend function\n");
    s.compile();
    RenderOptions md;
    md.format = OutputFormat::Markdown;
    HandlerOutcome a = s.call("pages/h.ms", "get.a", {}, md);
    CHECK_EQ(a.body, "*1*");
    CHECK_EQ(a.contentType, kMarkdownContentType);
    CHECK_EQ(s.call("pages/h.ms", "get.b", {}, md).body, "**b**\n");
    CHECK_EQ(s.call("pages/h.ms", "get.c", {}, md).body, "");
    CHECK_EQ(s.call("pages/h.ms", "get.c").body, "");
    CHECK_EQ(s.call("pages/h.ms", "get.a").body, "<div class=\"markdown\">\n<p><em>1</em></p>\n</div>\n");
}

TEST_CASE("ScriptHost: a large file is compiled in slices, while requests are served") {
    Scripts s;
    s.write("pages/q.ms", "get.quick = function(req)\n  return \"quick\"\nend function\n");
    s.compile();
    REQUIRE_MESSAGE(s.compiled.bundle, s.diagnostics());

    // A lib and a page of 7,500 lines each: many slices apiece.
    std::string lib, page = "import \"big\"\n";
    for (int i = 0; i < 2500; i++) {
        std::string n = std::to_string(i);
        lib += "f" + n + " = function(x)\n  return x + " + n + "\nend function\n";
        page += "g" + n + " = function(x)\n  return big.f" + n + "(x) * 2\nend function\n";
    }
    page += "get.sum = function(req)\n  return str(g0(1) + g2499(1))\nend function\n";
    s.write("lib/big.ms", lib);
    s.write("pages/big.ms", page);
    std::vector<CodeFile> pages, libs;
    s.readFiles(pages, libs);
    auto t0 = SteadyClock::now();
    auto compiling = std::async(std::launch::async, [&] { return s.host->compileScripts(pages, libs); });
    SteadyClock::duration worst{};
    int served = 0;
    while (compiling.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
        auto start = SteadyClock::now();
        HandlerOutcome o = s.call("pages/q.ms", "get.quick");
        worst = std::max(worst, SteadyClock::now() - start);
        CHECK_EQ(o.body, "quick");
        served++;
    }
    auto compileTime = SteadyClock::now() - t0;
    CompiledScripts result = compiling.get();
    REQUIRE_MESSAGE(result.bundle, "compile failed");
    MESSAGE("compile took ", std::chrono::duration_cast<std::chrono::milliseconds>(compileTime).count(),
            " ms; ", served, " requests served meanwhile, the slowest in ",
            std::chrono::duration_cast<std::chrono::microseconds>(worst).count(), " us");
    CHECK(served > 5);
    CHECK(worst < compileTime / 4);

    // What was compiled in slices works: (1 + 0) * 2 + (1 + 2499) * 2.
    s.app->scripts = result.bundle;
    HandlerOutcome o = s.call("pages/big.ms", "get.sum");
    REQUIRE_MESSAGE(o.kind == HandlerOutcome::Kind::Text, describe(o));
    CHECK_EQ(o.body, "5002");

    // And a data file of many slices.
    std::string data = "rules = {}\n";
    for (int i = 0; i < 1000; i++) data += "rules[\"/n" + std::to_string(i) + "\"] = \"login\"\n";
    s.write("access.ms", data);
    EvaluatedData d = s.host->evaluate(codeFile(s, "access.ms"), "rules");
    REQUIRE_MESSAGE(!d.error, d.error->message);
    CHECK(contains(toJson(d.value), "\"/n999\":\"login\""));
}
