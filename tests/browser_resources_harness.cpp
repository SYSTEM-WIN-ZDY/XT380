#include "../user/browser/browser_resources.h"

#include <cassert>
#include <cstdio>
#include <map>
#include <set>

namespace {
struct Plan
{
    unsigned progress_to_finish = 3;
    unsigned backoff_ms = 0;
    unsigned poll_cost_ms = 1;
    long long error = 0;
    bool finish_now = false;
};
std::map<std::string, Plan> plans;
std::map<std::string, unsigned> created, destroyed, progressed;
std::map<std::string, std::size_t> limits;
std::vector<std::string> starts, local_queries;
unsigned live_tasks, live_handles, peak_handles;
unsigned long long now_ms = 1000;

void fixture()
{
    assert(!live_tasks && !live_handles);
    plans.clear(); created.clear(); destroyed.clear(); progressed.clear();
    limits.clear(); starts.clear(); local_queries.clear();
    peak_handles = 0;
    now_ms = 1000;
}

bool local_fetch(const std::string &url, BrowserFetchResult &result)
{
    local_queries.push_back(url);
    if (url.find("data:") != 0) return false;
    result.ok = true;
    result.status_code = 200;
    result.final_url = url;
    result.content_type = "image/png";
    result.body = "inline-pixels";
    return true;
}

std::vector<const BrowserResourceQueue::Job *> drain(BrowserResourceQueue &queue)
{
    std::vector<const BrowserResourceQueue::Job *> result;
    for (unsigned turn = 0; queue.pending() && turn < 100; ++turn)
    {
        auto completed = queue.poll();
        result.insert(result.end(), completed.begin(), completed.end());
        assert(queue.active() <= 4 && live_handles <= 4);
    }
    assert(!queue.pending());
    return result;
}
} // namespace

extern "C" unsigned long long browser_http_now_ms() { return now_ms; }

// The queue uses the production public task API. This mock models a native
// handle separately from a task, so backoff owns no connection slot and a
// cancellation cannot accidentally start another attempt.
struct BrowserFetchTask::Impl
{
    enum class Phase { Start, Active, Backoff, Done };
    std::string url;
    BrowserFetchOptions options;
    BrowserFetchResult response;
    Phase phase = Phase::Start;
    unsigned progress = 0, attempts = 0;
    unsigned long long retry_at = 0;
    bool backed_off = false;

    Impl(const std::string &value, const BrowserFetchOptions &settings) : url(value), options(settings)
    {
        ++created[url]; ++live_tasks;
        limits[url] = options.max_response_bytes;
        response.final_url = url;
    }

    ~Impl()
    {
        cancel();
        ++destroyed[url]; --live_tasks;
    }

    void cancel()
    {
        if (phase == Phase::Done) return;
        if (phase == Phase::Active) --live_handles;
        response.ok = false;
        response.cancelled = true;
        response.error_code = -125;
        response.body.clear();
        phase = Phase::Done;
    }

    bool poll(bool allow_start)
    {
        if (phase == Phase::Done) return true;
        if (options.keep_running && !options.keep_running(options.user_data)) { cancel(); return true; }
        if (phase == Phase::Backoff)
        {
            if (now_ms < retry_at || !allow_start) return false;
            phase = Phase::Start;
        }
        if (phase == Phase::Start)
        {
            if (!allow_start) return false;
            phase = Phase::Active; progress = 0; ++attempts;
            starts.push_back(url);
            ++live_handles;
            peak_handles = std::max(peak_handles, live_handles);
            assert(live_handles <= 4);
        }
        const Plan &plan = plans[url];
        now_ms += plan.poll_cost_ms;
        ++progress;
        ++progressed[url];
        if (plan.backoff_ms && !backed_off)
        {
            backed_off = true; --live_handles;
            retry_at = now_ms + plan.backoff_ms;
            phase = Phase::Backoff;
            return false;
        }
        if (plan.finish_now || progress >= plan.progress_to_finish)
        {
            --live_handles;
            phase = Phase::Done;
            response.attempts = attempts;
            response.error_code = plan.error;
            response.ok = !plan.error;
            response.status_code = response.ok ? 200 : 0;
            if (response.ok) response.body = "body:" + url;
            return true;
        }
        return false;
    }
};

BrowserFetchTask::BrowserFetchTask(const std::string &url, const BrowserFetchOptions &options)
    : impl_(new Impl(url, options)) {}
BrowserFetchTask::~BrowserFetchTask() = default;
bool BrowserFetchTask::poll(bool allow_start) { return impl_->poll(allow_start); }
bool BrowserFetchTask::active() const { return impl_->phase == Impl::Phase::Active; }
bool BrowserFetchTask::done() const { return impl_->phase == Impl::Phase::Done; }
void BrowserFetchTask::cancel() { impl_->cancel(); }
const BrowserFetchResult &BrowserFetchTask::result() const { return impl_->response; }
BrowserFetchResult BrowserFetchTask::take_result()
{
    if (!done()) cancel();
    return std::move(impl_->response);
}

int main()
{
    fixture();
    {
        BrowserResourceQueue queue;
        BrowserFetchOptions options;
        options.max_response_bytes = 123456;
        queue.reset(options, nullptr);
        for (unsigned i = 0; i < 7; ++i)
        {
            const auto url = "https://a.test/image-" + std::to_string(i);
            plans[url].progress_to_finish = 100;
            assert(queue.enqueue(url, BrowserImage, 10));
        }
        assert(queue.enqueue("https://a.test/main.css", BrowserStylesheet, 0));
        assert(queue.enqueue("https://a.test/second.css", BrowserStylesheet, 0));
        plans["https://a.test/main.css"].progress_to_finish = 100;
        plans["https://a.test/second.css"].progress_to_finish = 100;
        assert(queue.poll().empty());
        assert(queue.active() == 4 && peak_handles == 4 && starts.size() == 4);
        assert(starts[0] == "https://a.test/main.css" && starts[1] == "https://a.test/second.css");
        assert(limits[starts[0]] == 256 * 1024 && limits[starts[2]] == options.max_response_bytes);
        for (unsigned i = 0; i < 10; ++i) assert(queue.poll().empty());
        assert(starts.size() == 4);
        queue.cancel();
        const auto cancelled = queue.poll();
        assert(cancelled.empty() && !queue.pending() && !queue.active());
        assert(queue.find("https://a.test/image-0")->response.cancelled);
        assert(queue.poll().empty() && starts.size() == 4); // Queued work cannot start after cancellation.
    }

    fixture();
    {
        BrowserResourceQueue queue;
        queue.reset({}, nullptr);
        assert(queue.enqueue("https://a.test/shared", BrowserImage, 10));
        assert(queue.enqueue("https://a.test/shared", BrowserStylesheet, 0));
        assert(queue.enqueue("https://a.test/failure", BrowserImage));
        plans["https://a.test/failure"].error = -71;
        for (unsigned i = 0; i < 6; ++i)
            assert(queue.enqueue("https://a.test/ok-" + std::to_string(i), BrowserImage));
        const auto *shared = queue.find("https://a.test/shared");
        assert(shared && shared->kind == (BrowserImage | BrowserStylesheet) && shared->priority == 0);
        const auto completed = drain(queue);
        assert(completed.size() == 8 && created[shared->url] == 1 && peak_handles == 4);
        std::set<std::string> delivered;
        for (const auto *job : completed)
        {
            assert(delivered.insert(job->url).second);
            assert(created[job->url] == 1 && destroyed[job->url] == 1);
            if (job->url == "https://a.test/failure") assert(!job->response.ok && job->response.error_code == -71);
            else assert(job->response.ok && job->response.body == "body:" + job->url);
        }
        assert(!queue.pending(BrowserStylesheet) && queue.poll().empty());
    }

    fixture();
    {
        BrowserResourceQueue queue;
        queue.reset({}, nullptr);
        const std::string retry = "https://a.test/retry";
        plans[retry].backoff_ms = 100;
        assert(queue.enqueue(retry, BrowserStylesheet, 0));
        for (const char *name : {"b", "c", "d", "replacement"})
        {
            const auto url = std::string("https://a.test/") + name;
            plans[url].progress_to_finish = 100;
            assert(queue.enqueue(url, BrowserImage));
        }
        assert(queue.poll().empty());
        assert(starts.size() == 5 && queue.active() == 4 && !queue.find(retry)->task->active());
        now_ms += 200;
        assert(queue.poll().empty() && starts.size() == 5); // Due retry respects already occupied slots.
        plans["https://a.test/replacement"].finish_now = true;
        assert(queue.poll().size() == 1);
        queue.poll();
        assert(starts.size() == 6 && starts.back() == retry && queue.active() == 4 && peak_handles == 4);
        queue.cancel(); queue.poll();
    }

    fixture();
    {
        BrowserResourceQueue queue;
        queue.reset({}, nullptr);
        plans["https://a.test/backoff"].backoff_ms = 20;
        queue.enqueue("https://a.test/backoff", BrowserImage);
        queue.poll();
        assert(!queue.active() && starts.size() == 1);
        queue.cancel(); now_ms += 100;
        auto completed = queue.poll();
        assert(completed.empty() && starts.size() == 1 && !queue.pending() && !queue.active());
        assert(queue.find("https://a.test/backoff")->response.cancelled);
        assert(queue.poll().empty());
    }

    fixture();
    {
        BrowserResourceQueue queue;
        queue.reset({}, nullptr);
        for (unsigned i = 0; i < 5; ++i)
        {
            const auto url = "https://old.test/" + std::to_string(i);
            plans[url].progress_to_finish = 100;
            queue.enqueue(url, BrowserImage);
        }
        queue.poll();
        assert(live_handles == 4 && live_tasks == 4);
        BrowserFetchResult stale;
        stale.ok = true; stale.status_code = 200; stale.body = "old cached response";
        assert(queue.provide("https://old.test/cached", stale, BrowserImage));
        queue.reset({}, nullptr);
        assert(!live_handles && !live_tasks && !queue.find("https://old.test/0"));
        assert(!queue.find("https://old.test/cached"));
        queue.enqueue("https://new.test/only", BrowserStylesheet, 0);
        const auto completed = drain(queue);
        assert(completed.size() == 1 && completed[0]->url == "https://new.test/only");
        assert(starts.size() == 5 && !created["https://old.test/4"]);
    }

    fixture();
    {
        BrowserResourceQueue queue;
        queue.reset({}, local_fetch);
        for (unsigned i = 0; i < 4; ++i)
        {
            const auto url = "https://a.test/active-" + std::to_string(i);
            plans[url].progress_to_finish = 100;
            queue.enqueue(url, BrowserImage);
        }
        const std::string data = "data:image/png;base64,cGl4ZWxz";
        queue.enqueue(data, BrowserImage);
        auto completed = queue.poll();
        assert(completed.size() == 1 && completed[0]->url == data && completed[0]->response.ok);
        assert(completed[0]->response.body == "inline-pixels" && !created[data]);
        assert(queue.active() == 4 && starts.size() == 4 && queue.poll().empty());
        queue.cancel(); queue.poll();
    }

    fixture();
    {
        BrowserResourceQueue queue;
        struct Context { BrowserResourceQueue *queue; bool cancelled = false; } context {&queue};
        BrowserFetchOptions options;
        options.user_data = &context;
        options.keep_running = [](void *data) {
            auto &state = *static_cast<Context *>(data);
            if (!state.cancelled) { state.cancelled = true; state.queue->cancel(); }
            return false;
        };
        queue.reset(options, local_fetch);
        queue.enqueue("https://a.test/cancel-trigger", BrowserStylesheet, 0);
        const std::string data = "data:image/png;base64,Y2FuY2VsbGVk";
        queue.enqueue(data, BrowserImage);
        const auto completed = queue.poll();
        assert(completed.empty() && starts.empty());
        const auto *cancelled = queue.find(data);
        assert(cancelled && cancelled->response.cancelled && !cancelled->response.ok &&
               cancelled->response.body.empty());
        assert(local_queries.size() == 1 && local_queries[0] == "https://a.test/cancel-trigger");
        assert(!created[data] && !queue.pending());
    }

    fixture();
    {
        BrowserResourceQueue queue;
        queue.reset({}, nullptr);
        BrowserFetchResult provided;
        provided.ok = true; provided.status_code = 200;
        provided.final_url = "https://a.test/already-cached";
        provided.body = "cached body";
        assert(queue.provide(provided.final_url, provided, BrowserStylesheet, 0));
        assert(queue.enqueue(provided.final_url, BrowserImage));
        assert(queue.pending() && queue.pending(BrowserStylesheet) && !queue.active());
        auto completed = queue.poll();
        assert(completed.size() == 1 && completed[0]->response.body == "cached body" && starts.empty());
        assert(completed[0]->kind == (BrowserStylesheet | BrowserImage));
        queue.release_body(provided.final_url);
        const auto *released = queue.find(provided.final_url);
        assert(released && released->response.ok && released->response.status_code == 200);
        assert(released->response.body.empty() && released->response.final_url == provided.final_url);
        assert(queue.poll().empty() && starts.empty());
        assert(!queue.pending());
        // A raw 2xx cache hit can replenish a released image without making
        // another network request. It becomes pending until delivered again.
        assert(queue.provide(provided.final_url, provided, BrowserImage));
        assert(queue.pending(BrowserImage));
        completed = queue.poll();
        assert(completed.size() == 1 && completed[0]->response.body == "cached body");
        assert(!queue.pending() && starts.empty() && queue.poll().empty());
    }

    fixture();
    {
        BrowserResourceQueue queue;
        queue.reset({}, nullptr);
        BrowserFetchResult image;
        image.ok = true; image.status_code = 200; image.final_url = "https://a.test/retained.png";
        image.body.resize(16 * 1024 * 1024, 'x');
        assert(queue.provide(image.final_url, image, BrowserImage));
        queue.enqueue("https://a.test/later.png", BrowserImage);
        queue.enqueue("https://a.test/critical.css", BrowserStylesheet, 0);
        queue.enqueue("https://a.test/app.js", BrowserScript, 1);
        const auto completed = queue.poll();
        assert(completed.size() == 1 && completed[0]->url == image.final_url);
        assert(starts.size() == 2 && starts[0] == "https://a.test/critical.css" &&
               starts[1] == "https://a.test/app.js");
        assert(limits["https://a.test/app.js"] >= 600 * 1024 && limits["https://a.test/app.js"] <= 8 * 1024 * 1024);
        assert(!created["https://a.test/later.png"] && queue.pending(BrowserImage));
        queue.release_body(image.final_url);
        queue.poll();
        assert(created["https://a.test/later.png"] == 1 && queue.active() == 3);
        const auto remaining = drain(queue);
        assert(remaining.size() == 3 && !queue.pending());
        for (const auto *job : remaining) assert(job->response.ok);
    }

    fixture();
    {
        BrowserResourceQueue queue;
        queue.reset({}, nullptr);
        queue.enqueue("https://a.test/inflight.png", BrowserImage);
        queue.poll();
        assert(queue.active() == 1);
        BrowserFetchResult retained;
        retained.ok = true; retained.status_code = 200;
        retained.body.resize(16 * 1024 * 1024, 'x');
        assert(queue.provide("https://a.test/held.png", retained, BrowserImage));
        queue.enqueue("https://a.test/paused.png", BrowserImage);
        auto completed = queue.poll();
        assert(completed.size() == 1 && completed[0]->url == "https://a.test/held.png");
        completed = queue.poll();
        assert(completed.size() == 1 && completed[0]->url == "https://a.test/inflight.png");
        assert(completed[0]->response.ok && !queue.active() && queue.pending());
        assert(starts.size() == 1 && !created["https://a.test/paused.png"]);
        queue.release_body("https://a.test/held.png");
        completed = drain(queue);
        assert(completed.size() == 1 && completed[0]->url == "https://a.test/paused.png");
    }

    fixture();
    {
        BrowserResourceQueue queue;
        queue.reset({}, nullptr);
        BrowserFetchResult cached;
        cached.ok = true; cached.status_code = 200; cached.body = "raw cache";
        const std::string image = "https://a.test/refetch.png";
        assert(queue.provide(image, cached, BrowserImage));
        assert(drain(queue).size() == 1 && starts.empty());
        queue.refetch_image(image); // The original body is still available.
        assert(!queue.pending() && queue.poll().empty());
        queue.release_body(image);
        queue.refetch_image(image);
        assert(queue.pending(BrowserImage) && !queue.find(image)->finished);
        const auto completed = drain(queue);
        assert(completed.size() == 1 && completed[0]->response.ok && created[image] == 1);
        assert(completed[0]->response.body == "body:" + image);
        for (unsigned i = 0; i < 5; ++i)
        {
            queue.refetch_image(image);
            assert(!queue.pending() && queue.poll().empty());
        }
        assert(starts.size() == 1);
    }

    fixture();
    {
        BrowserResourceQueue queue;
        queue.reset({}, nullptr);
        for (const auto &failure : {std::pair<bool, int> {true, 404}, {true, 500}, {false, 0}})
        {
            const std::string url = "https://a.test/failure-" + std::to_string(failure.second);
            BrowserFetchResult response;
            response.ok = failure.first; response.status_code = failure.second;
            response.error_code = response.ok ? 0 : -104;
            response.body = "failure body";
            assert(queue.provide(url, response, BrowserImage));
            assert(drain(queue).size() == 1);
            queue.release_body(url);
            for (unsigned i = 0; i < 5; ++i)
            {
                queue.refetch_image(url);
                assert(!queue.pending() && queue.poll().empty());
            }
            response.ok = true; response.status_code = 200; response.body = "replacement";
            assert(queue.provide(url, response, BrowserImage));
            assert(!queue.pending() && queue.poll().empty());
            assert(queue.find(url)->response.status_code == failure.second && !created[url]);
        }
        assert(starts.empty());
    }

    fixture();
    {
        BrowserResourceQueue queue;
        queue.reset({}, local_fetch);
        BrowserFetchResult cached;
        cached.ok = true; cached.status_code = 200; cached.body = "not yet delivered";
        assert(queue.provide("https://a.test/stale-ready", cached, BrowserImage));
        queue.enqueue("data:image/png;base64,c3RhbGU=", BrowserImage);
        assert(queue.pending() && !queue.active());
        queue.cancel();
        assert(!queue.pending() && !queue.active() && queue.poll().empty());
        assert(starts.empty() && local_queries.empty());
    }

    fixture();
    {
        BrowserResourceQueue queue;
        queue.reset({}, nullptr);
        std::vector<std::string> urls;
        for (unsigned i = 0; i < 4; ++i)
        {
            const std::string url = "https://a.test/fair-" + std::to_string(i);
            urls.push_back(url);
            plans[url].progress_to_finish = 100;
            plans[url].poll_cost_ms = 7; // Only two tasks fit in the 12ms cooperative budget.
            queue.enqueue(url, BrowserImage);
        }
        assert(queue.poll().empty() && starts.size() == 2);
        assert(queue.poll().empty() && starts.size() == 4 && queue.active() == 4);
        for (unsigned turn = 0; turn < 18; ++turn) assert(queue.poll().empty());
        for (const auto &url : urls) assert(progressed[url] == 10 && created[url] == 1);
        assert(peak_handles == 4);
        queue.cancel();
        assert(queue.poll().empty() && !queue.pending() && !queue.active());
    }

    fixture();
    {
        BrowserResourceQueue queue;
        queue.reset({}, nullptr);
        assert(!queue.enqueue("", BrowserImage));
        for (unsigned i = 0; i < 64; ++i) assert(queue.enqueue(std::to_string(i), BrowserImage));
        assert(!queue.enqueue("overflow", BrowserImage));
        assert(queue.enqueue("0", BrowserStylesheet, 0));
        queue.cancel();
        assert(queue.poll().empty() && starts.empty() && !queue.pending() && !queue.active());
    }
    assert(!live_tasks && !live_handles);
    fixture();
    {
        BrowserResourceQueue queue;
        queue.reset({}, nullptr);
        for (unsigned i = 0; i < 64; ++i)
            assert(queue.enqueue("https://a.test/decoded-" + std::to_string(i), BrowserImage));
        drain(queue);
        queue.release_body("https://a.test/decoded-0");
        assert(queue.enqueue("https://a.test/large-module.js", BrowserScript));
        assert(!queue.find("https://a.test/decoded-0"));
        assert(!queue.enqueue("https://a.test/unbounded-image", BrowserImage));
        drain(queue);
        assert(limits["https://a.test/large-module.js"] >= 600 * 1024);
        assert(limits["https://a.test/large-module.js"] <= 8 * 1024 * 1024);
    }

    fixture();
    {
        BrowserResourceQueue queue;
        queue.reset({}, nullptr);
        for (unsigned i = 0; i < 5; ++i)
        {
            const auto url = "https://a.test/shared-slots-" + std::to_string(i);
            plans[url].progress_to_finish = 100;
            assert(queue.enqueue(url, BrowserScript));
        }
        queue.poll(3); // A parser-blocking fetch and other external work share the same four slots.
        assert(queue.active() == 1 && starts.size() == 1);
        queue.poll(3);
        assert(queue.active() == 1 && starts.size() == 1);
        queue.poll(0);
        assert(queue.active() == 4 && starts.size() == 4);
        queue.cancel();
    }

    std::puts("browser resource queue: priority, four connections, dedup, backoff, cancel, reset and local data PASS");
}
