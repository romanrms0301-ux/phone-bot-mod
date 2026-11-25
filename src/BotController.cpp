#include "BotController.hpp"
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>

using namespace geode::prelude;

bool BotController::isEnabled() {
    const auto mod = Mod::get();
    if (!mod) {
        return false;
    }

    return mod->getSettingValue<bool>("bot-enabled");
}

void BotController::setEnabled(bool enabled) {
    const auto mod = Mod::get();
    if (!mod) {
        log::warn("Phone Bot: Mod no disponible, no se puede guardar la configuración.");
        return;
    }

    mod->setSettingValue("bot-enabled", enabled);
}

void BotController::logState() {
    const bool enabled = isEnabled();
    log::info("Phone Bot: estado actual = {}", enabled ? "activado" : "desactivado");
}

// Autoplay v4 (todos los vehículos): la v3 solo jugaba con el cubo y
// no tocaba nada en los demás modos. La v4 detecta en qué vehículo va
// el jugador y usa el control de cada uno:
//
//   - Cubo: salta cuando el obstáculo está cerca (igual que la v3).
//   - Robot: igual que el cubo, pero aguantando más el salto, porque
//     su salto crece con lo que se aguanta.
//   - UFO: toque corto cuando el obstáculo está cerca.
//   - Bola, spider y swing: cambian de gravedad cuando hay un pincho
//     en la superficie donde van (el suelo o el techo).
//   - Nave y wave: aguantar para subir, soltar para bajar. El bot
//     mantiene la nave/wave en el hueco: si el obstáculo está abajo,
//     sube; si está arriba, baja.
//
// El hook sigue en GJBaseGameLayer (update vive ahí, no en PlayLayer)
// y runBot solo actúa en un PlayLayer de verdad, así no corre en el
// editor. Los portales laterales (m_isSideways, gravedad girada) no
// se tocan en la v4.
//
// Reglas simples de primera versión: juegan las partes fáciles; las
// difíciles se afinan jugando, como pasó con el cubo. Los números
// (distancias, tiempos) están juntos abajo para ajustarlos fácil.
namespace {
    // Ventana de búsqueda de obstáculos para los modos de suelo.
    constexpr float kGroundScanDx = 150.f;
    constexpr float kGroundScanDy = 70.f;
    // Distancia a la que el cubo/robot saltan.
    constexpr float kJumpTriggerDx = 130.f;
    // Tiempo que se aguanta el botón al saltar.
    constexpr float kCubeHoldTime = 0.15f;
    constexpr float kRobotHoldTime = 0.30f;
    // Toque corto (UFO, bola, spider, swing).
    constexpr float kTapHoldTime = 0.05f;
    // Ventana de búsqueda para la bola/spider/swing.
    constexpr float kFlipScanDx = 120.f;
    // Tiempo mínimo entre cambios de gravedad (para no cambiar dos
    // veces por el mismo pincho).
    constexpr float kFlipCooldown = 0.3f;
    // Ventana de búsqueda para la nave/wave (vuelan, ven más arriba
    // y abajo).
    constexpr float kFlyScanDx = 150.f;
    constexpr float kFlyScanDy = 150.f;
}

class $modify(BotGameLayer, GJBaseGameLayer) {
    struct Fields {
        bool m_botHolding = false;
        float m_botHoldTimer = 0.f;
        float m_botFlipCooldown = 0.f;
    };

    void update(float dt) {
        runBot(dt);
        GJBaseGameLayer::update(dt);
    }

    // Busca el obstáculo más cercano delante del jugador dentro de la
    // ventana dada. Devuelve true si hay uno; dx/dy son su distancia
    // al jugador (dx > 0 delante, dy > 0 arriba).
    bool findNearestObstacle(float px, float py, float maxDx, float maxDy, float& outDx, float& outDy) {
        if (!m_objects) {
            return false;
        }

        float nearestDx = 1000000.f;
        float nearestDy = 0.f;
        bool found = false;

        const unsigned int count = m_objects->count();
        for (unsigned int i = 0; i < count; ++i) {
            auto* obj = typeinfo_cast<GameObject*>(m_objects->objectAtIndex(i));
            if (!obj) {
                continue;
            }

            const float dx = obj->getPositionX() - px;
            if (dx < -5.f || dx > maxDx) {
                continue;
            }

            const float dy = obj->getPositionY() - py;
            if (dy < -maxDy || dy > maxDy) {
                continue;
            }

            if (dx < nearestDx) {
                nearestDx = dx;
                nearestDy = dy;
                found = true;
            }
        }

        if (found) {
            outDx = nearestDx;
            outDy = nearestDy;
        }
        return found;
    }

    void releaseBotButton(PlayerObject* player) {
        if (m_fields->m_botHolding) {
            player->releaseButton(PlayerButton::Jump);
            m_fields->m_botHolding = false;
        }
    }

    void runBot(float dt) {
        // Solo en un nivel jugable, no en el editor.
        auto* layer = typeinfo_cast<PlayLayer*>(this);
        if (!layer) {
            return;
        }

        auto* player = m_player1;
        if (!player) {
            return;
        }

        if (m_fields->m_botFlipCooldown > 0.f) {
            m_fields->m_botFlipCooldown -= dt;
        }

        if (!BotController::isEnabled() || layer->m_isPaused || player->m_isDead) {
            releaseBotButton(player);
            return;
        }

        // Portales laterales: la gravedad está girada, no se tocan en la v4.
        if (player->m_isSideways) {
            releaseBotButton(player);
            return;
        }

        const bool ship = player->m_isShip;
        const bool ufo = player->m_isBird;
        const bool ball = player->m_isBall;
        const bool wave = player->m_isDart;
        const bool robot = player->m_isRobot;
        const bool spider = player->m_isSpider;
        const bool swing = player->m_isSwing;

        const float px = player->getPositionX();
        const float py = player->getPositionY();

        // --- Nave y wave: control continuo (aguantar/soltar) ---
        // No usan el temporizador de toque: cada cuadro deciden si
        // subir o bajar según dónde está el obstáculo más cercano.
        if (ship || wave) {
            float dx = 0.f, dy = 0.f;
            const bool found = findNearestObstacle(px, py, kFlyScanDx, kFlyScanDy, dx, dy);
            // Obstáculo abajo -> subir para pasarlo por arriba.
            // Obstáculo arriba (o nada delante) -> bajar.
            const bool shouldHold = found && dy < -10.f;
            if (shouldHold && !m_fields->m_botHolding) {
                player->pushButton(PlayerButton::Jump);
                m_fields->m_botHolding = true;
            } else if (!shouldHold && m_fields->m_botHolding) {
                player->releaseButton(PlayerButton::Jump);
                m_fields->m_botHolding = false;
            }
            return;
        }

        // --- Modos de toque: si estamos aguantando, esperar a soltar ---
        if (m_fields->m_botHolding) {
            m_fields->m_botHoldTimer -= dt;
            if (m_fields->m_botHoldTimer <= 0.f) {
                player->releaseButton(PlayerButton::Jump);
                m_fields->m_botHolding = false;
            }
            return;
        }

        // --- Bola, spider y swing: cambiar de gravedad ---
        // El peligro es el pincho en la superficie donde voy: en el
        // suelo, lo que está a mi altura o abajo; en el techo, lo que
        // está a mi altura o arriba. El suelo/techo mismos quedan
        // fuera (dy de unos -30/+30) para no cambiar sin parar.
        if (ball || spider || swing) {
            if (m_fields->m_botFlipCooldown > 0.f) {
                return;
            }

            float dx = 0.f, dy = 0.f;
            if (!findNearestObstacle(px, py, kFlipScanDx, kGroundScanDy, dx, dy)) {
                return;
            }

            const bool upsideDown = player->m_isUpsideDown;
            const bool threat = upsideDown ? (dy >= -20.f && dy < 15.f)
                                           : (dy > -15.f && dy <= 20.f);
            if (threat) {
                player->pushButton(PlayerButton::Jump);
                m_fields->m_botHolding = true;
                m_fields->m_botHoldTimer = kTapHoldTime;
                m_fields->m_botFlipCooldown = kFlipCooldown;
            }
            return;
        }

        // --- UFO: toque corto cuando el obstáculo está cerca ---
        // El UFO puede saltar en el aire, no hace falta estar en el suelo.
        if (ufo) {
            float dx = 0.f, dy = 0.f;
            if (!findNearestObstacle(px, py, 110.f, kGroundScanDy, dx, dy)) {
                return;
            }

            player->pushButton(PlayerButton::Jump);
            m_fields->m_botHolding = true;
            m_fields->m_botHoldTimer = kTapHoldTime;
            return;
        }

        // --- Cubo y robot: saltar desde el suelo (igual que la v3) ---
        if (!player->m_isOnGround) {
            return;
        }

        float dx = 0.f, dy = 0.f;
        if (!findNearestObstacle(px, py, kGroundScanDx, kGroundScanDy, dx, dy)) {
            return;
        }

        if (dx <= kJumpTriggerDx) {
            player->pushButton(PlayerButton::Jump);
            m_fields->m_botHolding = true;
            m_fields->m_botHoldTimer = robot ? kRobotHoldTime : kCubeHoldTime;
        }
    }
};
