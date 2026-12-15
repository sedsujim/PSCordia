#pragma once

#include <cstdint>

namespace pscordia {

/**
 * Inicialización de Orbis OS específica para el daemon en segundo plano (pscordiad).
 * Carga módulos internos de usuario, red y audio sin tocar VideoOut ni CommonDialog.
 */
class Ps4DaemonSystem {
public:
    Ps4DaemonSystem() = default;
    ~Ps4DaemonSystem();

    Ps4DaemonSystem(const Ps4DaemonSystem&) = delete;
    Ps4DaemonSystem& operator=(const Ps4DaemonSystem&) = delete;

    bool init();
    void shutdown();

    int32_t userId() const { return userId_; }
    bool isNetworkReady() const { return netReady_; }

private:
    bool initialized_ = false;
    bool netReady_ = false;
    int32_t userId_ = 0;
};

}  // namespace pscordia
