#pragma once

#include <memory>
#include <typeindex>
#include <typeinfo>
#include <unordered_map>

namespace simple_http {

// Type-keyed application state shared by every request on a Server.
class AppStateRegistry {
  public:
    template <typename T> void set(std::shared_ptr<T> value) {
        m_values[std::type_index(typeid(T))] = std::move(value);
    }

    template <typename T> [[nodiscard]] std::shared_ptr<T> get() const {
        const auto it = m_values.find(std::type_index(typeid(T)));
        if (it == m_values.end()) {
            return nullptr;
        }
        return std::static_pointer_cast<T>(it->second);
    }

  private:
    std::unordered_map<std::type_index, std::shared_ptr<void>> m_values;
};

} // namespace simple_http
