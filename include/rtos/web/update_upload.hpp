// SPDX-License-Identifier: MIT
//
// The HTTPS upload of update files (rtos/update/update_file.hpp): connects the server's streamed
// request bodies (HttpsServer::UploadHandler) to an rtos::update::Receiver, so a firmware, a
// package or a bundle of both goes from the browser into the slots without passing through RAM:
//
//   rtos::web::UpdateUpload<Server, decltype(fw), decltype(pkg)> upload{&fw, &pkg, identity,
//       {.target = node_id, .compat = facts.compat}, {.context = &auth, .allowed = &Auth::check}};
//   server.set_upload(upload.handler());      // POST /upload/update
//
// One upload at a time (a second one gets 409). The answer is JSON:
//   200 {"ok":true,"firmware":true,"package":false}    committed; a firmware starts after a restart
//   4xx {"ok":false,"error":"<rtos::update::message()>"} nothing committed
// The application learns about a commit through `committed` (restart, remount the package).
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>

#include "rtos/update/receiver.hpp"

namespace rtos::web {

template <class Server>
struct UploadAccess {
    void* context = nullptr;
    /// May this request upload (a session cookie, a role)? nullptr: everyone who reaches the server.
    bool (*allowed)(void* context, const typename Server::ApiRequest& request) noexcept = nullptr;
};

template <class Server, class Fw, class Pkg>
class UpdateUpload {
    using Rx = update::Receiver<Fw, Pkg>;
    using FwSlots = std::conditional_t<std::is_void_v<Fw>, int, Fw>;
    using PkgSlots = std::conditional_t<std::is_void_v<Pkg>, int, Pkg>;

public:
    using Committed = void (*)(void* context, const update::ReceiveResult& result) noexcept;

    UpdateUpload(FwSlots* firmware, PkgSlots* packages, const update::Identity& identity, const update::Expectation& expect,
                 const UploadAccess<Server>& access = {}) noexcept
        : rx_(firmware, packages, identity), expect_(expect), access_(access) {}
    UpdateUpload(const UpdateUpload&) = delete;
    UpdateUpload& operator=(const UpdateUpload&) = delete;

    /// After a commit (in the network thread, before the answer goes out).
    void on_committed(Committed f, void* context) noexcept {
        committed_ = f;
        committed_context_ = context;
    }
    /// The running firmware's compat id changed (never while it runs; for tests and re-mounts).
    void set_expectation(const update::Expectation& e) noexcept { expect_ = e; }

    [[nodiscard]] typename Server::UploadHandler handler(std::string_view prefix = "/upload/") noexcept {
        return {.context = this, .prefix = prefix, .begin = &begin, .data = &data, .end = &end, .cancel = &cancel};
    }

    [[nodiscard]] bool busy() const noexcept { return busy_; }
    [[nodiscard]] const update::ReceiveResult& last() const noexcept { return last_; }

private:
    using Response = typename Server::ApiResponse;

    static void refuse(Response& out, std::string_view status, update::Check c) noexcept {
        out.status = status;
        out.write(R"({"ok":false,"error":")");
        out.write(update::message(c));
        out.write(R"("})");
    }
    static std::string_view status_of(update::Check c) noexcept {
        switch (c) {
            case update::Check::too_large: return "413 Content Too Large";
            case update::Check::flash_error: return "500 Internal Server Error";
            default: return "422 Unprocessable Content";
        }
    }

    static bool begin(void* ctx, const typename Server::ApiRequest& r, std::uint64_t length, Response& out) noexcept {
        auto& self = *static_cast<UpdateUpload*>(ctx);
        if (self.access_.allowed != nullptr && !self.access_.allowed(self.access_.context, r)) {
            refuse(out, "401 Unauthorized", update::Check::aborted);
            return false;
        }
        if (self.busy_) {
            out.status = "409 Conflict";
            out.write(R"({"ok":false,"error":"another upload is running"})");
            return false;
        }
        if (const update::Check c = self.rx_.begin(length, self.expect_); c != update::Check::ok) {
            refuse(out, status_of(c), c);
            return false;
        }
        self.busy_ = true;
        self.session_ = r.id;
        return true;
    }

    static bool data(void* ctx, typename Server::SessionId id, std::span<const std::byte> bytes, Response& out) noexcept {
        auto& self = *static_cast<UpdateUpload*>(ctx);
        if (id != self.session_) {
            return false;
        }
        if (const update::Check c = self.rx_.write(bytes); c != update::Check::ok) {
            self.busy_ = false;
            self.last_ = {.check = c};
            refuse(out, status_of(c), c);
            return false;
        }
        return true;
    }

    static void end(void* ctx, typename Server::SessionId, Response& out) noexcept {
        auto& self = *static_cast<UpdateUpload*>(ctx);
        self.busy_ = false;
        self.last_ = self.rx_.finish();
        if (self.last_.check != update::Check::ok) {
            refuse(out, status_of(self.last_.check), self.last_.check);
            return;
        }
        if (self.committed_ != nullptr) {
            self.committed_(self.committed_context_, self.last_);
        }
        out.write(self.last_.firmware ? R"({"ok":true,"firmware":true,)" : R"({"ok":true,"firmware":false,)");
        out.write(self.last_.package ? R"("package":true})" : R"("package":false})");
    }

    static void cancel(void* ctx, typename Server::SessionId id) noexcept {
        auto& self = *static_cast<UpdateUpload*>(ctx);
        if (self.busy_ && id == self.session_) {
            self.rx_.abort();
            self.busy_ = false;
            self.last_ = {.check = update::Check::aborted};
        }
    }

    Rx rx_;
    update::Expectation expect_;
    UploadAccess<Server> access_;
    Committed committed_ = nullptr;
    void* committed_context_ = nullptr;
    bool busy_ = false;
    typename Server::SessionId session_ = 0;
    update::ReceiveResult last_{};
};

}  // namespace rtos::web
