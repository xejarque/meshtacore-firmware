/*
 * Perfiles de nodo del builder: companion, client_base y solar_repeater (en la interfaz "Router").
 *
 * Es una tabla declarativa y pura (sin DOM) para poder probarla desde Node: tests/node-profiles.test.js.
 * app.js solo la lee: añadir un perfil es añadir una fila, no otra rama `if`.
 *
 * El id `solar_repeater` se conserva por compatibilidad (tests, enlaces y peticiones ya guardadas); solo cambió su
 * texto visible a "Router".
 */
(function (root) {
  "use strict";

  const DEFAULT_PROFILE_ID = "companion";

  const PROFILES = {
    companion: {
      id: "companion",
      title: "Companion",
      // No retransmite: se lleva encima o va en interior.
      role: "CLIENT_MUTE",
      hasScreen: true,
      includeGps: "yes",
      gpsMode: "ENABLED",
      allowsRouterRole: false,
      leanFirmware: false,
    },
    client_base: {
      id: "client_base",
      title: "Client Base",
      // Nodo fijo en exterior (ciudad, azotea, balcón): prioridad a los favoritos.
      role: "CLIENT_BASE",
      hasScreen: false,
      includeGps: "no",
      gpsMode: "NOT_PRESENT",
      allowsRouterRole: false,
      leanFirmware: false,
    },
    solar_repeater: {
      id: "solar_repeater",
      title: "Router",
      // Montaña o nodo troncal: es el perfil que ya existía como "Repetidor Solar".
      role: "ROUTER",
      hasScreen: false,
      includeGps: "no",
      gpsMode: "NOT_PRESENT",
      allowsRouterRole: true,
      leanFirmware: true,
    },
  };

  // Flags que recortan el firmware de un repetidor sin móvil ni pantalla.
  const LEAN_FIRMWARE_FLAGS = [
    "-DMESHTASTIC_EXCLUDE_SCREEN=1",
    "-DMESHTASTIC_EXCLUDE_DISPLAY=1",
    "-DMESHTASTIC_EXCLUDE_CANNEDMESSAGES=1",
    "-DMESHTASTIC_EXCLUDE_ATAK=1",
    "-DMESHTASTIC_EXCLUDE_WAYPOINT=1",
    "-DMESHTASTIC_EXCLUDE_RANGETEST=1",
    // Un relé no sirve a ningún móvil: sin MeshCore companion (Ed25519 en cada trama y contactos en flash).
    "-DMESHTASTIC_ENABLE_MESHCORE_COMPANION=0",
    // Sin pantalla sobra flash: el repetidor siempre lleva el firewall (las builds nRF52 lo dejan fuera por defecto).
    "-DNEXUS_INCLUDE_FIREWALL=1",
  ];

  const NO_SCREEN_FLAGS = [
    "-DMESHTASTIC_EXCLUDE_SCREEN=1",
    "-DMESHTASTIC_EXCLUDE_DISPLAY=1",
  ];

  const NO_GPS_FLAG = "-DMESHTASTIC_EXCLUDE_GPS=1";

  // Un id desconocido (o vacío) cae en el perfil por defecto en vez de romper el formulario.
  function normalizeProfileId(id) {
    return Object.prototype.hasOwnProperty.call(PROFILES, id)
      ? id
      : DEFAULT_PROFILE_ID;
  }

  function getProfile(id) {
    return PROFILES[normalizeProfileId(id)];
  }

  // El firmware degrada ROUTER a CLIENT salvo que el build lleve USERPREFS_ALLOW_ROUTER_ROLE (NodeDB.cpp).
  function allowsRouterRole(id) {
    return getProfile(id).allowsRouterRole;
  }

  /*
   * Flags extra de compilación según el perfil y los dos ajustes que el usuario puede cambiar en el panel de ahorro.
   * `hasScreen` y `includeGps` llegan ya resueltos desde el formulario.
   * Sin la pila GPS el firmware no crea PositionModule y nunca emitiría la posición fija, así que con ella no se excluye.
   */
  function buildFlags(id, { hasScreen, includeGps, fixedPosition = false }) {
    const flags = [];
    if (getProfile(id).leanFirmware) flags.push(...LEAN_FIRMWARE_FLAGS);
    else if (!hasScreen) flags.push(...NO_SCREEN_FLAGS);
    if (includeGps === "no" && !fixedPosition) flags.push(NO_GPS_FLAG);
    return flags;
  }

  // ProMicro DIY con SX1262: la misma placa tiene un entorno con pantalla y otro sin ella (headless).
  const PROMICRO_SX1262 = "nrf52_promicro_diy_sx1262";
  const PROMICRO_SX1262_HEADLESS = "nrf52_promicro_diy_sx1262-noscreen";

  /*
   * Placa que se compila a partir de la que eligió el usuario (`chosenBoard`), la pantalla del perfil y el driver de
   * radio. Es una función de sus entradas: volver al perfil anterior devuelve la placa anterior.
   *
   * Solo la ProMicro SX1262 "normal" se pasa a su gemela headless cuando el perfil no tiene pantalla. Cualquier otra
   * placa que elija el usuario (la headless, la TCXO...) se respeta siempre, con el perfil que sea: una placa sin
   * pantalla puede ser Companion, se usa con el móvil por Bluetooth.
   */
  function resolveBoard(chosenBoard, { hasScreen, radioDriver }) {
    if (chosenBoard !== PROMICRO_SX1262) return chosenBoard;
    return !hasScreen && radioDriver === "sx1262"
      ? PROMICRO_SX1262_HEADLESS
      : PROMICRO_SX1262;
  }

  // Placas del desplegable que no tienen pantalla, sea cual sea el perfil.
  function isScreenlessBoard(board) {
    return board === PROMICRO_SX1262_HEADLESS;
  }

  const api = {
    isScreenlessBoard,
    DEFAULT_PROFILE_ID,
    PROFILES,
    PROMICRO_SX1262,
    PROMICRO_SX1262_HEADLESS,
    normalizeProfileId,
    getProfile,
    allowsRouterRole,
    buildFlags,
    resolveBoard,
  };
  if (typeof module !== "undefined" && module.exports) module.exports = api;
  else root.NodeProfiles = api;
})(typeof window !== "undefined" ? window : globalThis);
