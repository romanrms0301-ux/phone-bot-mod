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

// Autoplay v5 (Stereo Madness): la v4 trataba CUALQUIER objeto como
// obstáculo (bloques del suelo incluidos), así que el bot saltaba en
// cuanto podía, con el tiempo del salto decidido por el bloque del
// suelo más cercano y no por el pincho. Por eso llegó al intento 9
// y ahí se quedó: saltaba demasiado pronto o demasiado tarde según
// le tocara, y el salto corto (0.15 s) no daba para el pincho doble.
//
// La v5 solo mira peligros reales para el cubo:
//   - Pinchos y sierras: objetos con m_objectType == Hazard.
//   - Escalones: bloques sólidos cuya parte de arriba está por encima
//     del suelo donde va el jugador (pilares, escaleras). El suelo
//     normal queda fuera porque su parte de arriba está a la altura
//     de los pies del jugador.
//   - Jump pads amarillos: si hay uno antes que el peligro, el bot
//     NO salta y deja que el pad lo lance.
// Y mide el hueco entre bordes (no entre centros): gap = borde
// izquierdo del obstáculo - borde derecho del jugador, usando el
// tamaño real de cada objeto. Además mide el ancho del grupo de
// pinchos juntos: simple (1 pincho) salta corto y tarde, doble
// salta antes y aguantando más, triple aún antes y más largo.
// Los demás vehículos quedan igual que en la v4.
namespace {
    // Ventana de búsqueda de obstáculos para los modos de suelo.
    constexpr float kGroundScanDx = 150.f;
    constexpr float kGroundScanDy = 70.f;
    // Distancia a la que el robot salta (igual que la v4).
    constexpr float kJumpTriggerDx = 130.f;
    // Tiempo que se aguanta el botón al saltar (robot).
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

    // --- Cubo v5 (Stereo Madness): huecos medidos entre bordes ---
    // Distancia máxima (entre centros) a la que se busca el peligro.
    constexpr float kCubeScanDx = 180.f;
    // Hueco al que salta según el peligro: simple / doble / triple.
    // v5.1 (2026-12-12): el simple saltaba tarde y moría en el 1% de
    // Stereo Madness; ahora salta antes y aguanta más.
    constexpr float kCubeSingleTriggerGap = 125.f;
    constexpr float kCubeDoubleTriggerGap = 115.f;
    constexpr float kCubeTripleTriggerGap = 125.f;
    // Hueco al que salta para subirse a un escalón/pilar.
    constexpr float kCubeStepTriggerGap = 85.f;
    // Cuánto se aguanta el botón según el salto.
    constexpr float kCubeSingleHold = 0.20f;
    constexpr float kCubeDoubleHold = 0.28f;
    constexpr float kCubeTripleHold = 0.32f;
    constexpr float kCubeStepHold = 0.28f;
    constexpr float kCubeStepHighHold = 0.32f;
}

class $modify(BotGameLayer, GJBaseGameLayer) {
    struct Fields {
        bool m_botHolding = false;
        float m_botHoldTimer = 0.f;
        float m_botFlipCooldown = 0.f;
    };

    // Peligro real para el cubo: un pincho/sierra, o un escalón.
    struct CubeThreat {
        bool found = false;
        bool isStep = false;
        bool elevated = false;
        float gap = 1000000.f;
        float width = 0.f;
        float height = 0.f;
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

    // v5: busca el peligro real más cercano para el cubo. Solo cuenta
    // pinchos/sierras (Hazard) y escalones (bloques sólidos más altos
    // que el suelo). El suelo normal, la decoración y los portales no
    // cuentan, así que ya no dispara saltos falsos. El gap se mide
    // entre bordes con el tamaño real de cada objeto.
    CubeThreat findCubeThreat(float px, float py, float pHalfW, float pHalfH) {
        CubeThreat result;
        if (!m_objects) {
            return result;
        }

        const float playerBottom = py - pHalfH;
        const float playerTop = py + pHalfH;

        float hazardGap = 1000000.f;
        float hazardLeft = 0.f;
        float hazardBottom = 0.f;
        float stepGap = 1000000.f;
        float stepHeight = 0.f;
        float padGap = 1000000.f;

        const unsigned int count = m_objects->count();
        for (unsigned int i = 0; i < count; ++i) {
            auto* obj = typeinfo_cast<GameObject*>(m_objects->objectAtIndex(i));
            if (!obj) {
                continue;
            }

            const float dxC = obj->getPositionX() - px;
            if (dxC < -40.f || dxC > kCubeScanDx) {
                continue;
            }

            const float oHalfW = obj->getContentSize().width * obj->getScaleX() * 0.5f;
            const float oHalfH = obj->getContentSize().height * obj->getScaleY() * 0.5f;
            if (oHalfW <= 0.f || oHalfH <= 0.f) {
                continue;
            }

            const float gap = dxC - oHalfW - pHalfW;
            if (gap < -10.f || gap > 160.f) {
                continue;
            }

            const float oy = obj->getPositionY();
            const auto type = obj->m_objectType;

            if (type == GameObjectType::YellowJumpPad) {
                if (gap < padGap) {
                    padGap = gap;
                }
                continue;
            }

            if (type == GameObjectType::Hazard) {
                // Solo si el pincho está a la altura del jugador.
                if (oy + oHalfH <= playerBottom + 5.f || oy - oHalfH >= playerTop - 5.f) {
                    continue;
                }
                if (gap < hazardGap) {
                    hazardGap = gap;
                    hazardLeft = obj->getPositionX() - oHalfW;
                    hazardBottom = oy - oHalfH;
                }
                continue;
            }

            if (type == GameObjectType::Solid || type == GameObjectType::Slope ||
                type == GameObjectType::Breakable) {
                const float top = oy + oHalfH;
                // El suelo normal tiene la parte de arriba a la altura
                // de los pies: no es un escalón, se ignora.
                if (top <= playerBottom + 8.f) {
                    continue;
                }
                // Por encima de la cabeza: no estorba al cubo.
                if (oy - oHalfH >= playerTop) {
                    continue;
                }
                if (gap < stepGap) {
                    stepGap = gap;
                    stepHeight = top - playerBottom;
                }
                continue;
            }
        }

        // Un jump pad antes que el peligro lo lanza solo: no saltar.
        if (padGap <= hazardGap && padGap <= stepGap && padGap <= 120.f) {
            return result;
        }

        // Ancho del grupo de pinchos juntos (simple / doble / triple):
        // pinchos pegados, el siguiente empieza ~30 unidades después.
        float clusterWidth = 0.f;
        bool elevated = false;
        if (hazardGap < 1000000.f) {
            float clusterRight = hazardLeft;
            for (unsigned int i = 0; i < count; ++i) {
                auto* obj = typeinfo_cast<GameObject*>(m_objects->objectAtIndex(i));
                if (!obj || obj->m_objectType != GameObjectType::Hazard) {
                    continue;
                }
                const float oHalfW = obj->getContentSize().width * obj->getScaleX() * 0.5f;
                const float oHalfH = obj->getContentSize().height * obj->getScaleY() * 0.5f;
                if (oHalfW <= 0.f || oHalfH <= 0.f) {
                    continue;
                }
                const float left = obj->getPositionX() - oHalfW;
                if (left < hazardLeft - 5.f || left > hazardLeft + 75.f) {
                    continue;
                }
                const float oy = obj->getPositionY();
                if (oy + oHalfH <= playerBottom + 5.f || oy - oHalfH >= playerTop - 5.f) {
                    continue;
                }
                const float right = obj->getPositionX() + oHalfW;
                if (right > clusterRight) {
                    clusterRight = right;
                }
            }
            clusterWidth = clusterRight - hazardLeft;
            elevated = hazardBottom > playerBottom + 15.f;
        }

        if (hazardGap <= stepGap) {
            result.found = true;
            result.isStep = false;
            result.elevated = elevated;
            result.gap = hazardGap;
            result.width = clusterWidth;
        } else if (stepGap < 1000000.f) {
            result.found = true;
            result.isStep = true;
            result.gap = stepGap;
            result.height = stepHeight;
        }
        return result;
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

        // --- Robot: igual que la v4 ---
        if (robot) {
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
                m_fields->m_botHoldTimer = kRobotHoldTime;
            }
            return;
        }

        // --- Cubo v5 (Stereo Madness): saltar solo ante peligros reales ---
        if (!player->m_isOnGround) {
            return;
        }

        const float pHalfW = player->getContentSize().width * player->getScaleX() * 0.5f;
        const float pHalfH = player->getContentSize().height * player->getScaleY() * 0.5f;
        const CubeThreat threat = findCubeThreat(px, py, pHalfW, pHalfH);
        if (!threat.found) {
            return;
        }

        float triggerGap = kCubeSingleTriggerGap;
        float holdTime = kCubeSingleHold;
        if (threat.isStep) {
            triggerGap = kCubeStepTriggerGap;
            holdTime = threat.height > 60.f ? kCubeStepHighHold : kCubeStepHold;
        } else if (threat.elevated) {
            // Pincho encima de un pilar: salto largo y antes.
            triggerGap = kCubeDoubleTriggerGap;
            holdTime = kCubeDoubleHold;
        } else if (threat.width > 65.f) {
            // Triple o más: antes y con el salto completo.
            triggerGap = kCubeTripleTriggerGap;
            holdTime = kCubeTripleHold;
        } else if (threat.width > 35.f) {
            // Doble: antes y aguantando más que el simple.
            triggerGap = kCubeDoubleTriggerGap;
            holdTime = kCubeDoubleHold;
        }

        if (threat.gap <= triggerGap) {
            player->pushButton(PlayerButton::Jump);
            m_fields->m_botHolding = true;
            m_fields->m_botHoldTimer = holdTime;
            log::info("BOT salto v5.1 px={:.0f} gap={:.0f} ancho={:.0f} hold={} {}",
                px, threat.gap, threat.width, holdTime,
                threat.isStep ? "escalon" : "pincho");
        }
    }
};
