#pragma once

#include <memory>
#include <mutex>
#include <typeindex>
#include <typeinfo>
#include <unordered_map>

namespace simple_http {

// Type-keyed application state shared by every request on a Server.
class AppStateRegistry {
  public:
    template <typename T> void set(std::shared_ptr<T> value) {
        std::lock_guard<std::mutex> guard{m_mutex};
        if (m_frozen) {
            return;
        }
        m_values[std::type_index(typeid(T))] = std::move(value);
    }

    template <typename T> [[nodiscard]] std::shared_ptr<T> get() const {
        std::lock_guard<std::mutex> guard{m_mutex};
        const auto it = m_values.find(std::type_index(typeid(T)));
        if (it == m_values.end()) {
            return nullptr;
        }
        return std::static_pointer_cast<T>(it->second);
    }

    // Handlers hold raw pointers into these values; reject late replacement.
    void freeze() {
        std::lock_guard<std::mutex> guard{m_mutex};
        m_frozen = true;
    }

    // Roll back a failed start whose workers were never published.
    void unfreeze() noexcept {
        std::lock_guard<std::mutex> guard{m_mutex};
        m_frozen = false;
    }

  private:
    mutable std::mutex m_mutex;
    bool m_frozen{false};
    std::unordered_map<std::type_index, std::shared_ptr<void>> m_values;
};

} // namespace simple_http
