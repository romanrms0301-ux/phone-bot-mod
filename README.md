# Phone Bot Mod

Mod hecho para Geode en Windows, macOS, iOS y Android (32 y 64 bits) usando Geode v6.0.0 y Geometry Dash 2.2091.

El proyecto incluye un bot jugable (autoplay v5) que juega solo con todos los vehículos (cubo, nave, bola, UFO, wave, robot, spider y swing), y una configuración llamada `bot-enabled` para activarlo o desactivarlo.

La v5 mejora el cubo en Stereo Madness: el bot ya solo salta ante peligros de verdad (pinchos, sierras y escalones), no ante el suelo ni la decoración, y mide cada salto según el pincho que viene (simple, doble o triple). Los demás vehículos siguen igual que en la v4.

Actualmente está en fase de prototipo v1.0.0. El bot todavía no incluye un menú en el juego.

## Requisitos

- Geode SDK v6.0.0
- Geode CLI 4.0.0 o superior
- Geometry Dash 2.2091 en Windows, macOS, iOS y Android
- CMake 3.21 o superior

## Compilar

```
geode build
