#pragma once

#include <divisi/audio_take.hpp>

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <optional>

namespace divisi::recording {

/// Sanitized per-entry recovery warning. Paths and untrusted manifest text are
/// never returned; a take ID is present only when its directory name is a UUID.
struct AudioTakeRecoveryDiagnostic final {
    std::optional<std::string> takeId;
    std::string message;
};

struct AudioTakeRecoveryResult final {
    std::vector<AudioTakeReport> takes;
    std::vector<AudioTakeRecoveryDiagnostic> diagnostics;
};

/// Private implementation of the typed take writer. The directory is fixed by
/// the trusted Session/controller owner; no path comes from a client request.
class AudioTakeStorageImpl final : public divisi::AudioTakeStorage {
public:
    explicit AudioTakeStorageImpl(std::filesystem::path projectDirectory);
    ~AudioTakeStorageImpl() override;
    AudioTakeStorageImpl(AudioTakeStorageImpl&&) noexcept;
    AudioTakeStorageImpl& operator=(AudioTakeStorageImpl&&) noexcept;
    AudioTakeStorageImpl(const AudioTakeStorageImpl&) = delete;
    AudioTakeStorageImpl& operator=(const AudioTakeStorageImpl&) = delete;

    [[nodiscard]] std::unique_ptr<divisi::AudioTakeWriter> create(
        const AudioTakeRequest& request, std::string& error) override;
    [[nodiscard]] std::vector<AudioTakeReport> recover(
        std::string_view projectId, std::string& error) override;
    /// Validates entries independently so a corrupt/cross-root take does not hide
    /// unrelated healthy takes. A missing recordings directory is a clean result.
    [[nodiscard]] AudioTakeRecoveryResult recover_with_diagnostics(
        std::string_view projectId);
    [[nodiscard]] bool discard(std::string_view projectId,
                               std::string_view takeId,
                               std::string& error) override;

    /// Explicitly seals independently recoverable bytes from an interrupted
    /// segment and publishes an interrupted report; it never commits into Session.
    [[nodiscard]] bool settle(std::string_view projectId,
                              std::string_view takeId,
                              AudioTakeReport& report,
                              std::string& error);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace divisi::recording
