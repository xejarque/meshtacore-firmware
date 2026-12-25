// Meshtacore Custom Firmware Builder - Web Frontend

const REPO_OWNER = "xejarque";
const REPO_NAME = "meshtacore-firmware";
const DEFAULT_BRANCH = "main";
const WORKFLOW_FILE = "custom_builder.yml";

/** Perfil de nodo tal como se muestra en el cuerpo del issue de compilación. */
const PRESET_ISSUE_LABELS = {
  companion: "Companion (llevar encima o interiores, no repite)",
  client_base: "Client Base (nodo fijo exterior: ciudad, azotea, balcón)",
  solar_repeater: "Router (montañas, gran cobertura o nodos troncales)",
};

/** Ids of the dispatch runs that already exist, so the flasher never mistakes one of them for the new build. */
async function existingRunIds(token) {
  try {
    const res = await fetch(
      `https://api.github.com/repos/${REPO_OWNER}/${REPO_NAME}/actions/workflows/${WORKFLOW_FILE}/runs?event=workflow_dispatch&per_page=10`,
      {
        headers: {
          Accept: "application/vnd.github+json",
          Authorization: `Bearer ${token}`,
          "X-GitHub-Api-Version": "2022-11-28",
        },
      },
    );
    if (!res.ok) return [];
    return (await res.json()).workflow_runs.map((run) => run.id);
  } catch {
    return [];
  }
}
// GitHub answers 414 to the new-issue URL beyond roughly 8 KB.
const MAX_ISSUE_URL_LENGTH = 8000;

// Generates random 4-character hex suffix (e.g. "A3DC")
function getRandomHex(len = 4) {
  const chars = "0123456789ABCDEF";
  let res = "";
  for (let i = 0; i < len; i++) {
    res += chars[Math.floor(Math.random() * 16)];
  }
  return res;
}

function escapeAttr(text) {
  return String(text).replace(
    /[&<>"']/g,
    (c) =>
      ({
        "&": "&amp;",
        "<": "&lt;",
        ">": "&gt;",
        '"': "&quot;",
        "'": "&#39;",
      })[c],
  );
}

// Default Spanish community channel matrix
// Uplink enabled ONLY for Meshtastic channels by default, Downlink disabled
const DEFAULT_CHANNELS = [
  {
    slot: 0,
    enabled: true,
    name: "SFNarrow",
    psk: "AQ==",
    uplink: true,
    downlink: false,
    precision: 16,
    tag: "Primario",
    tagClass: "tag-primary",
  },
  {
    slot: 1,
    enabled: true,
    name: "Test",
    psk: "Ag==",
    uplink: true,
    downlink: false,
    precision: 0,
    tag: "Secundario",
    tagClass: "tag-secondary",
  },
  {
    slot: 2,
    enabled: true,
    name: "Bots",
    psk: "Ag==",
    uplink: true,
    downlink: false,
    precision: 0,
    tag: "Secundario",
    tagClass: "tag-secondary",
  },
  {
    slot: 3,
    enabled: true,
    name: "Catalunya",
    psk: "AQ==",
    uplink: true,
    downlink: false,
    precision: 0,
    tag: "Secundario",
    tagClass: "tag-secondary",
  },
  {
    slot: 4,
    enabled: true,
    name: "Barcelona",
    psk: "AQ==",
    uplink: true,
    downlink: false,
    precision: 0,
    tag: "Secundario",
    tagClass: "tag-secondary",
  },
  {
    slot: 5,
    enabled: true,
    name: "MC:Public",
    psk: "AQ==",
    uplink: false,
    downlink: false,
    precision: 0,
    tag: "MeshCore",
    tagClass: "tag-mc",
  },
  {
    slot: 6,
    enabled: true,
    name: "MC:#test",
    psk: "AQ==",
    uplink: false,
    downlink: false,
    precision: 0,
    tag: "MeshCore",
    tagClass: "tag-mc",
  },
  {
    slot: 7,
    enabled: true,
    name: "MC:#bot",
    psk: "AQ==",
    uplink: false,
    downlink: false,
    precision: 0,
    tag: "MeshCore",
    tagClass: "tag-mc",
  },
];

let channelsData = JSON.parse(JSON.stringify(DEFAULT_CHANNELS));

document.addEventListener("DOMContentLoaded", () => {
  const boardTarget = document.getElementById("boardTarget");
  const customTargetGroup = document.getElementById("customTargetGroup");
  const ownerLongName = document.getElementById("ownerLongName");
  const ownerShortName = document.getElementById("ownerShortName");
  const btnRollRandomName = document.getElementById("btnRollRandomName");
  const nexusMasterKey = document.getElementById("nexusMasterKey");
  const customMasterKeyGroup = document.getElementById("customMasterKeyGroup");
  const customMasterKey = document.getElementById("customMasterKey");
  const channelsTableBody = document.getElementById("channelsTableBody");
  const btnResetChannels = document.getElementById("btnResetChannels");
  const btnSingleChannel = document.getElementById("btnSingleChannel");
  const mqttEnabled = document.getElementById("mqttEnabled");
  const mqttFields = document.getElementById("mqttFields");
  const mqttProxy = document.getElementById("mqttProxy");
  const mqttNoNetworkNotice = document.getElementById("mqttNoNetworkNotice");
  const wifiNoNetworkNotice = document.getElementById("wifiNoNetworkNotice");
  const fixedLat = document.getElementById("fixedLat");
  const fixedLon = document.getElementById("fixedLon");
  const fixedAlt = document.getElementById("fixedAlt");
  const btnGeolocate = document.getElementById("btnGeolocate");
  const btnClearLocation = document.getElementById("btnClearLocation");
  const mapStatus = document.getElementById("mapStatus");
  const wifiEnabled = document.getElementById("wifiEnabled");
  const wifiFields = document.getElementById("wifiFields");
  const githubToken = document.getElementById("githubToken");
  const btnDispatch = document.getElementById("btnDispatch");
  const btnOpenActions = document.getElementById("btnOpenActions");
  const btnDownloadJson = document.getElementById("btnDownloadJson");
  const dispatchStatus = document.getElementById("dispatchStatus");
  const btnBuildViaIssue = document.getElementById("btnBuildViaIssue");
  const issueStatus = document.getElementById("issueStatus");

  // Preset Selector UI Elements (perfiles definidos en node-profiles.js)
  const presetRadios = document.querySelectorAll('input[name="nodePreset"]');
  const presetCards = {
    companion: document.getElementById("presetCompanionLabel"),
    client_base: document.getElementById("presetClientBaseLabel"),
    solar_repeater: document.getElementById("presetSolarRepeaterLabel"),
  };
  const profileRoleNotice = document.getElementById("profileRoleNotice");
  const solarIncludeGps = document.getElementById("solarIncludeGps");
  const solarRadioDriver = document.getElementById("solarRadioDriver");
  const hasScreen = document.getElementById("hasScreen");
  const enableBluetooth = document.getElementById("enableBluetooth");
  const gpsMode = document.getElementById("gpsMode");

  // Timezone UI Elements
  const timezoneString = document.getElementById("timezoneString");
  const tzBadge = document.getElementById("tzBadge");
  const tzHelper = document.getElementById("tzHelper");
  const btnTzPeninsula = document.getElementById("btnTzPeninsula");
  const btnTzCanarias = document.getElementById("btnTzCanarias");
  const btnTzUtc = document.getElementById("btnTzUtc");

  // Custom LoRa UI Elements
  const loraPreset = document.getElementById("loraPreset");
  const btnToggleCustomLora = document.getElementById("btnToggleCustomLora");
  const customLoraContainer = document.getElementById("customLoraContainer");
  const loraOverrideFreq = document.getElementById("loraOverrideFreq");
  const loraBandwidth = document.getElementById("loraBandwidth");
  const loraSpreadFactor = document.getElementById("loraSpreadFactor");
  const loraCodingRate = document.getElementById("loraCodingRate");
  const loraTxPower = document.getElementById("loraTxPower");
  const loraHopLimit = document.getElementById("loraHopLimit");
  const loraChannelNum = document.getElementById("loraChannelNum");
  const loraOkToMqtt = document.getElementById("loraOkToMqtt");
  const loraIgnoreMqtt = document.getElementById("loraIgnoreMqtt");

  // Advanced Behavior UI Elements
  const deviceRole = document.getElementById("deviceRole");
  const nexusBaseTexts = document.getElementById("nexusBaseTexts");
  const meshcoreRelayMode = document.getElementById("meshcoreRelayMode");
  const rebroadcastMode = document.getElementById("rebroadcastMode");
  const muteNoticeBaseTexts = document.getElementById("muteNoticeBaseTexts");
  const muteNoticeRebroadcast = document.getElementById(
    "muteNoticeRebroadcast",
  );
  const muteNoticeMeshcoreRelay = document.getElementById(
    "muteNoticeMeshcoreRelay",
  );
  const fixedBlePin = document.getElementById("fixedBlePin");
  const nodeInfoBroadcastSecs = document.getElementById(
    "nodeInfoBroadcastSecs",
  );
  const positionBroadcastInterval = document.getElementById(
    "positionBroadcastInterval",
  );
  const deviceTelemInterval = document.getElementById("deviceTelemInterval");
  const smartPosition = document.getElementById("smartPosition");

  // Live JSON preview textarea
  const prefsJsonPreview = document.getElementById("prefsJsonPreview");

  // Timezone Helpers & Auto-Detection
  function setTimezone(val, label, isManual = false) {
    if (timezoneString) timezoneString.value = val;
    if (tzBadge) {
      tzBadge.textContent = isManual ? `Manual: ${label}` : label;
    }
    if (tzHelper) {
      tzHelper.textContent = isManual
        ? `Configuración manual seleccionada: ${label}.`
        : `Detectada automáticamente: ${label}. Ajusta el reloj de hardware y pantalla del nodo.`;
    }
    if (typeof updateLivePreview === "function") updateLivePreview();
  }

  if (btnTzPeninsula) {
    btnTzPeninsula.addEventListener("click", () => {
      setTimezone("CET-1CEST,M3.5.0,M10.5.0/3", "Península (CET)", true);
    });
  }
  if (btnTzCanarias) {
    btnTzCanarias.addEventListener("click", () => {
      setTimezone("WET0WEST,M3.5.0/1,M10.5.0", "Canarias (WET)", true);
    });
  }
  if (btnTzUtc) {
    btnTzUtc.addEventListener("click", () => {
      setTimezone("UTC0", "UTC", true);
    });
  }

  function detectInitialTimezone() {
    try {
      const iana = Intl.DateTimeFormat().resolvedOptions().timeZone || "";
      const lower = iana.toLowerCase();
      if (lower.includes("canary")) {
        setTimezone(
          "WET0WEST,M3.5.0/1,M10.5.0",
          "Canarias (Detectada por navegador)",
        );
      } else if (
        iana.includes("Madrid") ||
        iana.includes("Paris") ||
        iana.includes("Berlin") ||
        iana.includes("Rome") ||
        iana.includes("Brussels") ||
        iana.includes("Amsterdam")
      ) {
        setTimezone(
          "CET-1CEST,M3.5.0,M10.5.0/3",
          "Península / Europa Central (CET)",
        );
      } else if (
        iana.includes("London") ||
        iana.includes("Lisbon") ||
        iana.includes("Dublin")
      ) {
        setTimezone("GMT0BST,M3.5.0/1,M10.5.0", "Reino Unido / Portugal (GMT)");
      } else if (iana.includes("America/Buenos_Aires")) {
        setTimezone("ART3", "Argentina (ART)");
      } else if (iana.includes("America/Mexico")) {
        setTimezone("CST6", "México (CST)");
      } else if (iana.includes("UTC") || iana.includes("GMT")) {
        setTimezone("UTC0", "UTC");
      } else {
        setTimezone("CET-1CEST,M3.5.0,M10.5.0/3", `Navegador: ${iana}`);
      }
    } catch (e) {
      setTimezone("CET-1CEST,M3.5.0,M10.5.0/3", "Península (CET)");
    }
  }
  detectInitialTimezone();

  function syncTimezoneWithCoords(lat, lon) {
    if (lat >= 27.0 && lat <= 29.8 && lon >= -18.5 && lon <= -13.0) {
      setTimezone(
        "WET0WEST,M3.5.0/1,M10.5.0",
        "Canarias (Detectada por ubicación)",
      );
    } else if (lat >= 35.0 && lat <= 44.5 && lon >= -9.5 && lon <= 4.5) {
      setTimezone(
        "CET-1CEST,M3.5.0,M10.5.0/3",
        "Península (Detectada por ubicación)",
      );
    }
  }

  // Keeps the primary channel in step with the LoRa preset while the user has not edited it.
  function syncPrimaryChannelWithPreset() {
    if (BuildPrefs.syncPrimaryChannel(channelsData[0], loraPreset.value))
      renderChannelsTable();
  }

  // SFNarrow is a fixed frequency: where it does not fit, LongFast takes its place until the region allows it again.
  let movedFromSfnarrow = false;
  function syncPresetWithRegion() {
    const fits = BuildPrefs.sfnarrowFits(
      document.getElementById("loraRegion").value,
    );
    loraPreset.querySelector(
      'option[value="custom_sfnarrow_default"]',
    ).disabled = !fits;
    if (!fits && loraPreset.value === "custom_sfnarrow_default") {
      loraPreset.value = "modem_preset_long_fast";
      movedFromSfnarrow = true;
    } else if (fits && movedFromSfnarrow) {
      loraPreset.value = "custom_sfnarrow_default";
      movedFromSfnarrow = false;
    }
    syncCustomLoraVisibility();
  }

  // Custom LoRa Container Toggle
  function syncCustomLoraVisibility() {
    if (loraPreset.value === "custom") {
      customLoraContainer.classList.remove("hidden");
    } else {
      customLoraContainer.classList.add("hidden");
    }
    syncPrimaryChannelWithPreset();
    if (typeof updateLivePreview === "function") updateLivePreview();
  }

  if (loraPreset) {
    loraPreset.addEventListener("change", () => {
      movedFromSfnarrow = false;
      syncCustomLoraVisibility();
    });
  }

  if (btnToggleCustomLora) {
    btnToggleCustomLora.addEventListener("click", () => {
      if (customLoraContainer.classList.contains("hidden")) {
        loraPreset.value = "custom";
        movedFromSfnarrow = false;
        customLoraContainer.classList.remove("hidden");
      } else {
        customLoraContainer.classList.add("hidden");
        if (loraPreset.value === "custom") {
          loraPreset.value = "custom_sfnarrow_default";
        }
      }
      syncPresetWithRegion();
    });
  }

  // Role Restrictions (e.g. CLIENT_MUTE must not repeat or force base texts)
  let nexusManifest = null; // options.manifest.json, cargado por loadNexusOptions()
  let prevBaseTexts = nexusBaseTexts ? nexusBaseTexts.checked : true;
  let prevRebroadcast = rebroadcastMode ? rebroadcastMode.value : "ALL";
  let prevMeshcoreRelay = meshcoreRelayMode ? meshcoreRelayMode.value : "AUTO";

  function syncRoleRestrictions() {
    if (!deviceRole) return;
    const isMute = deviceRole.value === "CLIENT_MUTE";

    if (isMute) {
      if (nexusBaseTexts) {
        if (!nexusBaseTexts.disabled) {
          prevBaseTexts = nexusBaseTexts.checked;
        }
        nexusBaseTexts.checked = false;
        nexusBaseTexts.disabled = true;
      }
      if (muteNoticeBaseTexts) muteNoticeBaseTexts.style.display = "block";

      if (rebroadcastMode) {
        if (!rebroadcastMode.disabled) {
          prevRebroadcast = rebroadcastMode.value;
        }
        rebroadcastMode.value = "NONE";
        rebroadcastMode.disabled = true;
      }
      if (muteNoticeRebroadcast) muteNoticeRebroadcast.style.display = "block";

      if (meshcoreRelayMode) {
        if (!meshcoreRelayMode.disabled) {
          prevMeshcoreRelay = meshcoreRelayMode.value;
        }
        meshcoreRelayMode.value = "OFF";
        meshcoreRelayMode.disabled = true;
      }
      if (muteNoticeMeshcoreRelay)
        muteNoticeMeshcoreRelay.style.display = "block";
    } else {
      // Only what CLIENT_MUTE locked gets restored: otherwise the user's current choice would be overwritten.
      if (nexusBaseTexts?.disabled) {
        nexusBaseTexts.disabled = false;
        nexusBaseTexts.checked =
          prevBaseTexts !== undefined ? prevBaseTexts : true;
      }
      if (muteNoticeBaseTexts) muteNoticeBaseTexts.style.display = "none";

      if (rebroadcastMode?.disabled) {
        rebroadcastMode.disabled = false;
        rebroadcastMode.value = prevRebroadcast;
      }
      if (muteNoticeRebroadcast) muteNoticeRebroadcast.style.display = "none";

      if (meshcoreRelayMode?.disabled) {
        meshcoreRelayMode.disabled = false;
        meshcoreRelayMode.value = prevMeshcoreRelay;
      }
      if (muteNoticeMeshcoreRelay)
        muteNoticeMeshcoreRelay.style.display = "none";
    }

    if (window.NexusOptions && nexusManifest)
      window.NexusOptions.applyRoles(nexusManifest, deviceRole.value);
    if (typeof updateLivePreview === "function") updateLivePreview();
  }

  if (deviceRole) {
    deviceRole.addEventListener("change", syncRoleRestrictions);
    syncRoleRestrictions();
  }

  // Load saved token if present
  try {
    localStorage.removeItem("meshtacore_gh_token");
  } catch {
    // storage bloqueado: nada que migrar
  }
  const savedToken = sessionStorage.getItem("meshtacore_gh_token");
  if (savedToken) {
    githubToken.value = savedToken;
  }
  githubToken.addEventListener("input", () => {
    sessionStorage.setItem("meshtacore_gh_token", githubToken.value.trim());
  });

  // Roll initial random name on load
  function rollRandomName() {
    const hex = getRandomHex(4);
    ownerLongName.value = `Meshtacore ${hex}`;
    ownerShortName.value = hex;
  }
  rollRandomName();

  btnRollRandomName.addEventListener("click", rollRandomName);

  // The board the user picked from the list. The build target is derived from it (see syncBoard), so switching
  // profile or driver back and forth always returns to this board.
  let chosenBoard = boardTarget.value;

  // Toggle custom board target input
  boardTarget.addEventListener("change", () => {
    if (boardTarget.value === "custom") {
      customTargetGroup.classList.remove("hidden");
    } else {
      customTargetGroup.classList.add("hidden");
    }
    // The board never changes the profile or the role: a screenless board can be a Companion too.
    chosenBoard = boardTarget.value;
    applyBoardAndDriver();
  });

  // Preset Selector Logic (Companion, Client Base, Router)
  function selectedProfileId() {
    const checked = document.querySelector('input[name="nodePreset"]:checked');
    return NodeProfiles.normalizeProfileId(checked ? checked.value : "");
  }

  function selectProfile(id) {
    const radio = document.querySelector(
      `input[name="nodePreset"][value="${id}"]`,
    );
    if (radio) radio.checked = true;
  }

  // Writes the build target derived from the chosen board, the profile's screen and the radio driver.
  function syncBoard(profileHasScreen) {
    const wasScreenless = NodeProfiles.isScreenlessBoard(boardTarget.value);
    boardTarget.value = NodeProfiles.resolveBoard(chosenBoard, {
      hasScreen: profileHasScreen,
      radioDriver: solarRadioDriver ? solarRadioDriver.value : "sx1262",
    });
    if (!hasScreen) return;
    // A screenless board has no screen whatever the profile says (a Companion can run on it).
    if (NodeProfiles.isScreenlessBoard(boardTarget.value))
      hasScreen.checked = false;
    else if (wasScreenless) hasScreen.checked = profileHasScreen;
  }

  // A new board or driver only moves the build target: what the user already chose stays as it is.
  function applyBoardAndDriver() {
    syncBoard(NodeProfiles.getProfile(selectedProfileId()).hasScreen);
    applyBoardCapabilities();
  }

  // A new profile resets the settings it owns to its defaults.
  function updatePresetUI() {
    const profile = NodeProfiles.getProfile(selectedProfileId());

    Object.entries(presetCards).forEach(([id, card]) => {
      if (card) card.classList.toggle("active", id === profile.id);
    });

    // The role belongs to the profile: the selector only shows it.
    if (deviceRole) {
      deviceRole.value = profile.role;
      deviceRole.disabled = true;
      syncRoleRestrictions();
    }
    if (profileRoleNotice)
      profileRoleNotice.textContent = `Rol que aplica este perfil: ${profile.role}.`;

    if (hasScreen) hasScreen.checked = profile.hasScreen;
    if (solarIncludeGps) solarIncludeGps.value = profile.includeGps;
    if (gpsMode) gpsMode.value = profile.gpsMode;

    applyBoardAndDriver();
  }

  // A board with no network of its own can only reach MQTT through the phone, and has no WiFi
  // config at all. The selector marks those options or groups with data-networking="0".
  let proxyAutoSet = false;

  function boardHasNetworking() {
    if (!boardTarget || boardTarget.value === "custom") return true;
    const opt = boardTarget.selectedOptions && boardTarget.selectedOptions[0];
    const group = opt && opt.parentElement;
    return ![opt, group].some((el) => el?.dataset?.networking === "0");
  }

  function applyBoardCapabilities() {
    const wired = boardHasNetworking();

    if (mqttNoNetworkNotice)
      mqttNoNetworkNotice.style.display = wired ? "none" : "block";
    if (wifiNoNetworkNotice)
      wifiNoNetworkNotice.style.display = wired ? "none" : "block";

    if (wifiEnabled) {
      wifiEnabled.disabled = !wired;
      if (!wired && wifiEnabled.checked) {
        wifiEnabled.checked = false;
        if (wifiFields) wifiFields.classList.add("hidden");
      }
    }

    // Without a network of its own, MQTT only works through the phone proxy.
    if (mqttProxy) {
      if (!wired && !mqttProxy.checked) {
        mqttProxy.checked = true;
        proxyAutoSet = true;
      } else if (wired && proxyAutoSet) {
        mqttProxy.checked = false;
        proxyAutoSet = false;
      }
    }

    if (typeof updateLivePreview === "function") updateLivePreview();
  }

  if (mqttProxy) {
    mqttProxy.addEventListener("change", () => {
      proxyAutoSet = false;
    });
  }

  presetRadios.forEach((radio) =>
    radio.addEventListener("change", updatePresetUI),
  );
  updatePresetUI();

  if (solarIncludeGps) {
    solarIncludeGps.addEventListener("change", () => {
      if (solarIncludeGps.value === "no" && gpsMode) {
        gpsMode.value = "NOT_PRESENT";
      } else if (solarIncludeGps.value === "yes" && gpsMode) {
        gpsMode.value = "ENABLED";
      }
      if (typeof updateLivePreview === "function") updateLivePreview();
    });
  }

  if (solarRadioDriver) {
    // The driver changes the board only through the profile logic, never on its own.
    solarRadioDriver.addEventListener("change", applyBoardAndDriver);
  }

  // Toggle Custom Master Key input
  nexusMasterKey.addEventListener("change", () => {
    if (nexusMasterKey.value === "custom") {
      customMasterKeyGroup.classList.remove("hidden");
    } else {
      customMasterKeyGroup.classList.add("hidden");
    }
  });

  // Toggle MQTT fields
  mqttEnabled.addEventListener("change", () => {
    if (mqttEnabled.checked) {
      mqttFields.classList.remove("hidden");
    } else {
      mqttFields.classList.add("hidden");
    }
  });

  // Tópico raíz: muestra como valor real el que se usará (msh/<región>) mientras el usuario no escriba uno propio.
  const mqttRootInput = document.getElementById("mqttRoot");
  const loraRegionSelect = document.getElementById("loraRegion");
  function syncMqttRootDefault() {
    if (mqttRootInput.dataset.userEdited === "1") return;
    mqttRootInput.value = `msh/${loraRegionSelect.value}`;
  }
  mqttRootInput.addEventListener("input", () => {
    mqttRootInput.dataset.userEdited = mqttRootInput.value.trim() ? "1" : "0";
    if (!mqttRootInput.value.trim()) syncMqttRootDefault();
  });
  loraRegionSelect.addEventListener("change", syncMqttRootDefault);
  syncMqttRootDefault();

  // Toggle WiFi fields
  wifiEnabled.addEventListener("change", () => {
    if (wifiEnabled.checked) {
      wifiFields.classList.remove("hidden");
    } else {
      wifiFields.classList.add("hidden");
    }
  });

  // Render Editable Channels Table
  function renderChannelsTable() {
    channelsTableBody.innerHTML = "";
    channelsData.forEach((ch, idx) => {
      const tr = document.createElement("tr");
      if (!ch.enabled) tr.classList.add("ch-disabled");

      tr.innerHTML = `
        <td style="text-align: center;">
          <input type="checkbox" class="ch-checkbox ch-toggle-enable" data-idx="${idx}" ${ch.enabled ? "checked" : ""} />
        </td>
        <td>
          <code>Ch ${ch.slot}</code>
          <span class="tag ${ch.tagClass}">${ch.tag}</span>
        </td>
        <td>
          <input type="text" class="ch-input ch-field-name" data-idx="${idx}" value="${escapeAttr(ch.name)}" maxlength="11" placeholder="${idx === 0 ? "(el del perfil)" : "Nombre"}" />
        </td>
        <td>
          <input type="text" class="ch-input font-mono ch-field-psk" data-idx="${idx}" value="${escapeAttr(ch.psk)}" placeholder="AQ== / Ag== / Clave" title="Clave en Base64 o Hexadecimal" />
        </td>
        <td style="text-align: center;">
          <input type="checkbox" class="ch-checkbox ch-field-uplink" data-idx="${idx}" ${ch.uplink ? "checked" : ""} />
        </td>
        <td style="text-align: center;">
          <input type="checkbox" class="ch-checkbox ch-field-downlink" data-idx="${idx}" ${ch.downlink ? "checked" : ""} />
        </td>
        <td>
          <select class="ch-input ch-field-precision" data-idx="${idx}">
            <option value="16" ${ch.precision === 16 ? "selected" : ""}>16 (~360 m)</option>
            <option value="14" ${ch.precision === 14 ? "selected" : ""}>14 (~1,5 km)</option>
            <option value="12" ${ch.precision === 12 ? "selected" : ""}>12 (~5,8 km)</option>
            <option value="10" ${ch.precision === 10 ? "selected" : ""}>10 (~23 km)</option>
            <option value="0" ${ch.precision === 0 ? "selected" : ""}>0 (Sin pos)</option>
          </select>
        </td>
      `;

      channelsTableBody.appendChild(tr);
    });

    // Wire table event listeners
    channelsTableBody.querySelectorAll(".ch-toggle-enable").forEach((el) => {
      el.addEventListener("change", (e) => {
        const i = parseInt(e.target.dataset.idx, 10);
        channelsData[i].enabled = e.target.checked;
        const row = e.target.closest("tr");
        if (e.target.checked) row.classList.remove("ch-disabled");
        else row.classList.add("ch-disabled");
      });
    });

    channelsTableBody.querySelectorAll(".ch-field-name").forEach((el) => {
      el.addEventListener("input", (e) => {
        const i = parseInt(e.target.dataset.idx, 10);
        channelsData[i].name = e.target.value.trim();
        channelsData[i].autoBlank = false;
        if (window.NexusOptions) window.NexusOptions.refreshBitLabels();
      });
    });

    channelsTableBody.querySelectorAll(".ch-field-psk").forEach((el) => {
      el.addEventListener("input", (e) => {
        const i = parseInt(e.target.dataset.idx, 10);
        channelsData[i].psk = e.target.value.trim();
      });
    });

    channelsTableBody.querySelectorAll(".ch-field-uplink").forEach((el) => {
      el.addEventListener("change", (e) => {
        const i = parseInt(e.target.dataset.idx, 10);
        channelsData[i].uplink = e.target.checked;
      });
    });

    channelsTableBody.querySelectorAll(".ch-field-downlink").forEach((el) => {
      el.addEventListener("change", (e) => {
        const i = parseInt(e.target.dataset.idx, 10);
        channelsData[i].downlink = e.target.checked;
      });
    });

    channelsTableBody.querySelectorAll(".ch-field-precision").forEach((el) => {
      el.addEventListener("change", (e) => {
        const i = parseInt(e.target.dataset.idx, 10);
        channelsData[i].precision = parseInt(e.target.value, 10);
      });
    });
    // Los nombres de la tabla también son las etiquetas de "Canales donde responde el bot".
    if (window.NexusOptions) window.NexusOptions.refreshBitLabels();
  }

  renderChannelsTable();
  loraRegionSelect.addEventListener("change", syncPresetWithRegion);
  syncPresetWithRegion(); // the browser can restore another region or preset on reload

  // Reset to Spanish defaults
  btnResetChannels.addEventListener("click", () => {
    channelsData = JSON.parse(JSON.stringify(DEFAULT_CHANNELS));
    BuildPrefs.syncPrimaryChannel(channelsData[0], loraPreset.value);
    renderChannelsTable();
    updateLivePreview();
  });

  // Configure single channel only (Ch 0)
  btnSingleChannel.addEventListener("click", () => {
    channelsData.forEach((ch, idx) => {
      ch.enabled = idx === 0;
    });
    renderChannelsTable();
    updateLivePreview();
  });

  // --- Interactive Leaflet Map & Geolocation ---
  let map = null;
  let marker = null;
  const SPAIN_CENTER = [40.4168, -3.7038];

  function initMap() {
    const mapContainer = document.getElementById("locationMap");
    if (window.L && mapContainer) {
      map = L.map("locationMap").setView(SPAIN_CENTER, 6);

      L.tileLayer("https://{s}.tile.openstreetmap.org/{z}/{x}/{y}.png", {
        maxZoom: 19,
        attribution: "© OpenStreetMap",
      }).addTo(map);

      marker = L.marker(SPAIN_CENTER, { draggable: true });

      marker.on("dragend", (e) => {
        const pos = e.target.getLatLng();
        setCoordsFromMap(pos.lat, pos.lng);
      });

      map.on("click", (e) => {
        if (!map.hasLayer(marker)) {
          marker.addTo(map);
        }
        marker.setLatLng(e.latlng);
        setCoordsFromMap(e.latlng.lat, e.latlng.lng);
      });
    }
  }

  function setCoordsFromMap(lat, lon) {
    fixedLat.value = lat.toFixed(6);
    fixedLon.value = lon.toFixed(6);
    mapStatus.innerHTML = `Coordenadas seleccionadas: <strong>${lat.toFixed(6)}, ${lon.toFixed(6)}</strong>`;
    syncTimezoneWithCoords(lat, lon);
    if (typeof updateLivePreview === "function") updateLivePreview();
  }

  function syncMapFromInputs() {
    const lat = parseFloat(fixedLat.value);
    const lon = parseFloat(fixedLon.value);
    if (!isNaN(lat) && !isNaN(lon) && map && marker) {
      if (!map.hasLayer(marker)) {
        marker.addTo(map);
      }
      marker.setLatLng([lat, lon]);
      map.setView([lat, lon], 14);
      mapStatus.innerHTML = `Coordenadas seleccionadas: <strong>${lat.toFixed(6)}, ${lon.toFixed(6)}</strong>`;
      syncTimezoneWithCoords(lat, lon);
      if (typeof updateLivePreview === "function") updateLivePreview();
    }
  }

  fixedLat.addEventListener("input", syncMapFromInputs);
  fixedLon.addEventListener("input", syncMapFromInputs);

  async function fetchIpLocation() {
    mapStatus.innerHTML = "Consultando ubicación aproximada por red/IP...";
    try {
      const res = await fetch("https://ipwho.is/");
      const data = await res.json();
      if (data && data.success && data.latitude && data.longitude) {
        const lat = data.latitude;
        const lon = data.longitude;
        fixedLat.value = lat.toFixed(6);
        fixedLon.value = lon.toFixed(6);
        if (map && marker) {
          if (!map.hasLayer(marker)) marker.addTo(map);
          marker.setLatLng([lat, lon]);
          map.setView([lat, lon], 13);
        }
        const cityStr = [data.city, data.region].filter(Boolean).join(", ");
        mapStatus.innerHTML = `Ubicación detectada por red (${escapeAttr(cityStr || "Aproximada")}): <strong>${lat.toFixed(6)}, ${lon.toFixed(6)}</strong>.<br><small style="color: var(--accent-blue);">El navegador o el sistema denegó el GPS exacto. Puedes afinar la posición haciendo clic o arrastrando el marcador en el mapa.</small>`;
        syncTimezoneWithCoords(lat, lon);
        if (
          data.timezone &&
          data.timezone.id &&
          data.timezone.id.toLowerCase().includes("canary")
        ) {
          setTimezone(
            "WET0WEST,M3.5.0/1,M10.5.0",
            "Canarias (Detectada por IP)",
          );
        }
        if (typeof updateLivePreview === "function") updateLivePreview();
      } else {
        throw new Error(data.message || "Sin respuesta");
      }
    } catch (err) {
      mapStatus.innerHTML = `No se pudo obtener la ubicación automática (${escapeAttr(err.message)}). Puedes hacer clic directamente en cualquier punto del mapa para fijar tu posición.`;
    }
  }

  btnGeolocate.addEventListener("click", () => {
    mapStatus.textContent = "Obteniendo ubicación del dispositivo...";
    if (!navigator.geolocation) {
      fetchIpLocation();
      return;
    }

    navigator.geolocation.getCurrentPosition(
      (pos) => {
        const lat = pos.coords.latitude;
        const lon = pos.coords.longitude;
        const alt = pos.coords.altitude
          ? Math.round(pos.coords.altitude)
          : null;

        fixedLat.value = lat.toFixed(6);
        fixedLon.value = lon.toFixed(6);
        if (alt !== null) {
          fixedAlt.value = alt;
        }

        if (map && marker) {
          if (!map.hasLayer(marker)) marker.addTo(map);
          marker.setLatLng([lat, lon]);
          map.setView([lat, lon], 15);
        }
        mapStatus.innerHTML = `Ubicación detectada vía GPS/WiFi: <strong>${lat.toFixed(6)}, ${lon.toFixed(6)}</strong>${alt ? ` (Alt: ${alt}m)` : ""}`;
        syncTimezoneWithCoords(lat, lon);
        if (typeof updateLivePreview === "function") updateLivePreview();
      },
      (err) => {
        console.warn("navigator.geolocation falló, recurriendo a IP:", err);
        fetchIpLocation();
      },
      { enableHighAccuracy: false, timeout: 8000, maximumAge: 300000 },
    );
  });

  btnClearLocation.addEventListener("click", () => {
    fixedLat.value = "";
    fixedLon.value = "";
    fixedAlt.value = "";
    if (map && marker && map.hasLayer(marker)) {
      map.removeLayer(marker);
      map.setView(SPAIN_CENTER, 6);
    }
    mapStatus.textContent =
      "Haz clic o arrastra el marcador para fijar la posición exacta del nodo.";
    if (typeof updateLivePreview === "function") updateLivePreview();
  });

  // Initialize map
  initMap();

  // Open Actions in GitHub
  btnOpenActions.addEventListener("click", () => {
    const url = `https://github.com/${REPO_OWNER}/${REPO_NAME}/actions/workflows/${WORKFLOW_FILE}`;
    window.open(url, "_blank");
  });

  // Collect form inputs
  function getFormData() {
    const target = boardTarget.value;
    const customTarget = document.getElementById("customTarget").value.trim();
    const longName = ownerLongName.value.trim();
    const shortName = ownerShortName.value.trim();
    const hasScreen = document.getElementById("hasScreen").checked;
    const enableBluetooth = document.getElementById("enableBluetooth").checked;
    const forceCleanInstall =
      document.getElementById("forceCleanInstall").checked;
    const deviceRole = document.getElementById("deviceRole").value;
    const isMute = deviceRole === "CLIENT_MUTE";
    const mcRelay = isMute
      ? "OFF"
      : document.getElementById("meshcoreRelayMode").value;
    const mcAdvert =
      document.getElementById("meshcoreAdvertHours").value.trim() || "12";
    const mcRegions = document
      .getElementById("meshcoreRegionsDef")
      .value.trim();
    const mcHome = document.getElementById("meshcoreHomeRegion").value.trim();
    const mcDef = document.getElementById("meshcoreDefaultRegion").value.trim();
    const baseTexts = isMute
      ? false
      : document.getElementById("nexusBaseTexts")
        ? document.getElementById("nexusBaseTexts").checked
        : true;
    const keyChoice = nexusMasterKey.value;
    const masterKey =
      keyChoice === "custom" ? customMasterKey.value.trim() : keyChoice;

    const loraRegion = document.getElementById("loraRegion").value;
    const loraPresetVal = document.getElementById("loraPreset").value;
    const gpsMode = document.getElementById("gpsMode").value;
    const lat = fixedLat.value.trim();
    const lon = fixedLon.value.trim();
    const alt = fixedAlt.value.trim();

    const tzStr = timezoneString
      ? timezoneString.value.trim()
      : "CET-1CEST,M3.5.0,M10.5.0/3";

    // Custom LoRa fields
    const freqVal = loraOverrideFreq
      ? loraOverrideFreq.value.trim()
      : "869.618";
    const bwVal = loraBandwidth ? loraBandwidth.value : "62";
    const sfVal = loraSpreadFactor ? loraSpreadFactor.value : "7";
    const crVal = loraCodingRate ? loraCodingRate.value : "6";
    const txVal = loraTxPower ? loraTxPower.value.trim() : "22";
    const hopVal = loraHopLimit ? loraHopLimit.value.trim() : "7";
    const chNumVal = loraChannelNum ? loraChannelNum.value.trim() : "0";
    const okMqttVal = loraOkToMqtt ? loraOkToMqtt.checked : true;
    const ignMqttVal = loraIgnoreMqtt ? loraIgnoreMqtt.checked : false;

    // Advanced behavior
    const rebroadcastVal = isMute
      ? "NONE"
      : rebroadcastMode
        ? rebroadcastMode.value
        : "ALL";
    const blePinVal = fixedBlePin ? fixedBlePin.value.trim() : "";
    const nodeInfoSecsVal = nodeInfoBroadcastSecs
      ? nodeInfoBroadcastSecs.value.trim()
      : "43200";
    const posSecsVal = positionBroadcastInterval
      ? positionBroadcastInterval.value.trim()
      : "2147483647";
    const telemSecsVal = deviceTelemInterval
      ? deviceTelemInterval.value.trim()
      : "2147483647";
    const smartPosVal = smartPosition ? smartPosition.checked : false;

    const isMqttOn = mqttEnabled.checked;
    const isMqttProxy = document.getElementById("mqttProxy").checked;
    const mAddress = document.getElementById("mqttAddress").value.trim();
    const mRoot = document.getElementById("mqttRoot").value.trim();
    const mUser = document.getElementById("mqttUsername").value.trim();
    const mPass = document.getElementById("mqttPassword").value.trim();
    const mEnc = document.getElementById("mqttEncryption").checked;
    const mTls = document.getElementById("mqttTls").checked;

    const wifiOn = wifiEnabled.checked;
    const wifiSsid = document.getElementById("wifiSsid").value.trim();
    const wifiPassword = document.getElementById("wifiPassword").value.trim();

    const profileId = selectedProfileId();
    const includeGps = solarIncludeGps ? solarIncludeGps.value : "no";
    const radioDriver = solarRadioDriver ? solarRadioDriver.value : "sx1262";

    const extraBuildFlags = NodeProfiles.buildFlags(profileId, {
      hasScreen,
      includeGps,
      fixedPosition: Boolean(lat && lon),
    });
    const extraFlagsStr = extraBuildFlags.join(" ");

    return {
      target: target,
      custom_target: customTarget,
      node_preset: profileId,
      solar_include_gps: includeGps,
      solar_radio_driver: radioDriver,
      extra_build_flags: extraFlagsStr,
      owner_long_name: NexusOptions.utf8Cut(longName, 24),
      owner_short_name: NexusOptions.utf8Cut(shortName, 4),
      has_screen: hasScreen,
      enable_bluetooth: enableBluetooth,
      force_clean_install: forceCleanInstall,
      enable_meshcore: true,
      meshcore_advert_hours: mcAdvert,
      meshcore_relay_mode: mcRelay,
      meshcore_regions_def: mcRegions,
      meshcore_home_region: mcHome,
      meshcore_default_region: mcDef,
      nexus_base_texts: baseTexts,
      nexus_master_key: masterKey,
      device_role: deviceRole,
      lora_region: loraRegion,
      lora_preset_mode: loraPresetVal,
      lora_override_freq: freqVal,
      lora_bandwidth: bwVal,
      lora_spread_factor: sfVal,
      lora_coding_rate: crVal,
      lora_tx_power: txVal,
      lora_hop_limit: hopVal,
      lora_channel_num: chNumVal,
      lora_ok_to_mqtt: okMqttVal,
      lora_ignore_mqtt: ignMqttVal,
      timezone_string: tzStr,
      rebroadcast_mode: rebroadcastVal,
      fixed_ble_pin: blePinVal,
      node_info_broadcast_secs: nodeInfoSecsVal,
      position_broadcast_interval: posSecsVal,
      device_telem_interval: telemSecsVal,
      smart_position: smartPosVal,
      channels_preset: "repo_default_5_channels",
      channels_json: JSON.stringify(channelsData),
      mqtt_enabled: isMqttOn,
      mqtt_proxy: isMqttProxy,
      mqtt_address: mAddress || BuildPrefs.MQTT_DEFAULTS.address,
      mqtt_root: mRoot || `msh/${loraRegion}`,
      mqtt_username: mUser || BuildPrefs.MQTT_DEFAULTS.username,
      mqtt_password: mPass || BuildPrefs.MQTT_DEFAULTS.password,
      mqtt_encryption_enabled: mEnc,
      mqtt_tls_enabled: mTls,
      // "No GPS" may still compile the GPS code in (for the fixed position): the firmware must not look for one.
      gps_mode: includeGps === "no" ? "NOT_PRESENT" : gpsMode,
      fixed_latitude: lat,
      fixed_longitude: lon,
      fixed_altitude: alt,
      wifi_enabled: wifiOn,
      wifi_ssid: wifiSsid,
      wifi_password: wifiPassword,
      admin_key: "",
    };
  }

  // 1-Click Build via GitHub Issue Bot (No token needed, works for any user)
  if (btnBuildViaIssue) {
    btnBuildViaIssue.addEventListener("click", async () => {
      const data = getFormData();
      let prefs;
      try {
        prefs = buildUserPrefs(data);
      } catch (err) {
        if (issueStatus) {
          issueStatus.className = "status-msg status-error";
          issueStatus.classList.remove("hidden");
          issueStatus.textContent = `Revisa la configuración: ${err.message}`;
        }
        return;
      }

      const issueTitle = `[Build Request] ${data.target} - ${data.owner_short_name || "Node"}`;

      const configPayload = {
        target: data.target,
        custom_target: data.custom_target,
        node_preset: data.node_preset,
        owner_long_name: data.owner_long_name,
        owner_short_name: data.owner_short_name,
        has_screen: data.has_screen,
        enable_bluetooth: data.enable_bluetooth,
        device_role: data.device_role,
        lora_region: data.lora_region,
        lora_preset_mode: data.lora_preset_mode,
        timezone_string: data.timezone_string,
        extra_build_flags: data.extra_build_flags,
        custom_userprefs: prefs,
      };

      const presetLabel = PRESET_ISSUE_LABELS[data.node_preset];

      let encryptedConfig;
      try {
        encryptedConfig = await BuildCrypto.encryptBuildRequest(configPayload);
      } catch (err) {
        if (issueStatus) {
          issueStatus.className = "status-msg status-error";
          issueStatus.classList.remove("hidden");
          issueStatus.textContent = `No se pudo cifrar la solicitud: ${err.message}`;
        }
        return;
      }

      const issueBody = `### ⚙️ Solicitud de Compilación Automática de Firmware Meshtacore

- **Placa Objetivo:** \`${data.target}\`
- **Perfil de Nodo:** ${presetLabel}
- **Nombre del Nodo:** \`${data.owner_long_name}\` (\`${data.owner_short_name}\`)
- **Zona Horaria:** \`${data.timezone_string}\`
- **Rol:** \`${data.device_role}\` | **Región LoRa:** \`${data.lora_region}\`
- **Flags Extra de Optimización:** \`${data.extra_build_flags || "Ninguno (Estándar)"}\`

🔒 _La configuración (claves, contraseñas...) viaja cifrada: solo el bot de compilación puede leerla._

\`\`\`meshtacore-build-config-enc
${encryptedConfig}
\`\`\`

> ℹ️ _Pulsa **"Submit new issue"** abajo para que el bot de GitHub Actions empiece a compilar tu firmware y te adjunte el enlace de descarga en este mismo hilo._`;

      const url = `https://github.com/${REPO_OWNER}/${REPO_NAME}/issues/new?title=${encodeURIComponent(issueTitle)}&body=${encodeURIComponent(issueBody)}`;

      if (url.length > MAX_ISSUE_URL_LENGTH) {
        if (issueStatus) {
          issueStatus.className = "status-msg status-error";
          issueStatus.classList.remove("hidden");
          issueStatus.textContent = `Tu configuración es demasiado grande para enviarla así. Quita algún canal o algún ajuste opcional e inténtalo de nuevo.`;
        }
        return;
      }

      if (issueStatus) {
        issueStatus.className = "status-msg status-success";
        issueStatus.classList.remove("hidden");
        issueStatus.innerHTML = `
          <strong>Se ha abierto una pestaña de GitHub.</strong><br>
          Ve a esa pestaña y pulsa el botón verde <strong>«Submit new issue»</strong>. Si GitHub te pide entrar, usa tu cuenta (o crea una gratis). Después tarda entre 5 y 20 minutos y GitHub te avisará por correo.<br>
          Si no se ha abierto la pestaña, pulsa el enlace de abajo.<br>
          <a href="${url}" target="_blank" style="color: var(--accent-blue); font-weight: 600; text-decoration: underline; margin-top: 6px; display: inline-block;">
            Abrir mi solicitud en GitHub ↗
          </a>
        `;
      }

      window.open(url, "_blank");
    });
  }

  // Trigger GitHub Actions workflow dispatch via REST API
  btnDispatch.addEventListener("click", async () => {
    const token = githubToken.value.trim();
    dispatchStatus.className = "status-msg status-loading";
    dispatchStatus.classList.remove("hidden");
    dispatchStatus.textContent = "Conectando con GitHub Actions...";

    if (!token) {
      dispatchStatus.className = "status-msg status-error";
      dispatchStatus.innerHTML = `
        <strong>Se requiere un GitHub Token</strong><br>
        Introduce tu Personal Access Token con permiso <code>workflow</code> para disparar la compilación,
        o utiliza el botón <em>"Abrir pestaña Actions en GitHub"</em> para ejecutarlo directamente en la web de GitHub.
      `;
      return;
    }

    const data = getFormData();
    let prefs;
    try {
      prefs = buildUserPrefs(data);
    } catch (err) {
      dispatchStatus.className = "status-msg status-error";
      dispatchStatus.textContent = `Revisa la configuración: ${err.message}`;
      return;
    }

    let encryptedConfig;
    try {
      encryptedConfig = await BuildCrypto.encryptBuildRequest({
        custom_userprefs: prefs,
      });
    } catch (err) {
      dispatchStatus.className = "status-msg status-error";
      dispatchStatus.textContent = `No se pudo cifrar la solicitud: ${err.message}`;
      return;
    }

    const payload = {
      ref: DEFAULT_BRANCH,
      inputs: {
        target: data.target,
        custom_target: data.custom_target,
        owner_long_name: data.owner_long_name,
        owner_short_name: data.owner_short_name,
        has_screen: data.has_screen ? "true" : "false",
        device_role: data.device_role,
        lora_region: data.lora_region,
        lora_preset_mode: data.lora_preset_mode,
        channels_preset: data.channels_preset,
        enable_bluetooth: data.enable_bluetooth ? "true" : "false",
        enable_meshcore: data.enable_meshcore ? "true" : "false",
        mqtt_address: data.mqtt_address,
        gps_mode: data.gps_mode,
        fixed_latitude: data.fixed_latitude,
        fixed_longitude: data.fixed_longitude,
        fixed_altitude: data.fixed_altitude,
        wifi_ssid: data.wifi_ssid,
        // Secrets (wifi password, master key, PSKs...) only travel inside the encrypted blob.
        encrypted_config: encryptedConfig,
        extra_build_flags: data.extra_build_flags,
      },
    };

    try {
      const url = `https://api.github.com/repos/${REPO_OWNER}/${REPO_NAME}/actions/workflows/${WORKFLOW_FILE}/dispatches`;
      const knownRunIds = await existingRunIds(token);
      const dispatchedAtMs = Date.now();
      const res = await fetch(url, {
        method: "POST",
        headers: {
          Accept: "application/vnd.github+json",
          Authorization: `Bearer ${token}`,
          "X-GitHub-Api-Version": "2022-11-28",
          "Content-Type": "application/json",
        },
        body: JSON.stringify(payload),
      });

      if (res.status === 204) {
        dispatchStatus.className = "status-msg status-success";
        const runUrl = `https://github.com/${REPO_OWNER}/${REPO_NAME}/actions/workflows/${WORKFLOW_FILE}`;
        dispatchStatus.innerHTML = `
          <strong>¡Compilación iniciada con éxito!</strong><br>
          GitHub Actions está compilando tu firmware para la placa <strong>${data.target}</strong>.<br>
          <a href="${runUrl}" target="_blank" style="color: var(--accent-blue); font-weight: 600; text-decoration: underline; margin-top: 6px; display: inline-block;">
            Ver progreso de compilación en GitHub Actions ↗
          </a>
        `;
        // The USB flasher panel (flasher-builder.js) follows this build and offers to flash it.
        document.dispatchEvent(
          new CustomEvent("meshtacore:build-dispatched", {
            detail: { dispatchedAtMs, knownRunIds },
          }),
        );
      } else {
        const errorData = await res.json().catch(() => ({}));
        dispatchStatus.className = "status-msg status-error";
        dispatchStatus.innerHTML = `
          <strong>Error ${res.status}:</strong> ${escapeAttr(errorData.message || res.statusText)}<br>
          Verifica que tu token tenga el permiso de <code>workflow</code> y que la rama sea correcta.
        `;
      }
    } catch (err) {
      dispatchStatus.className = "status-msg status-error";
      dispatchStatus.textContent = `Error de red: ${err.message}`;
    }
  });

  function buildUserPrefs(data) {
    return BuildPrefs.buildUserPrefs(data, {
      channels: channelsData,
      nexusManifest,
      nexusOptions: window.NexusOptions,
    });
  }

  // Live preview updater
  function updateLivePreview() {
    if (!prefsJsonPreview) return;
    try {
      const data = getFormData();
      const prefs = buildUserPrefs(data);
      prefsJsonPreview.value = JSON.stringify(prefs, null, 2);
    } catch (err) {
      console.warn("Error generando previsualización JSON:", err);
    }
  }

  // Hook all inputs in form for live preview
  const formEl = document.getElementById("builderForm");
  if (formEl) {
    formEl.addEventListener("input", updateLivePreview);
    formEl.addEventListener("change", updateLivePreview);
  }

  // Generate & Download userPrefs.jsonc
  btnDownloadJson.addEventListener("click", () => {
    const data = getFormData();
    let prefs;
    try {
      prefs = buildUserPrefs(data);
    } catch (err) {
      dispatchStatus.className = "status-msg status-error";
      dispatchStatus.classList.remove("hidden");
      dispatchStatus.textContent = `Revisa la configuración: ${err.message}`;
      return;
    }

    const blob = new Blob([JSON.stringify(prefs, null, 2)], {
      type: "application/json",
    });
    const url = URL.createObjectURL(blob);
    const a = document.createElement("a");
    a.href = url;
    a.download = "userPrefs.jsonc";
    a.click();
    URL.revokeObjectURL(url);
  });

  // Opciones avanzadas de Nexus: se dibujan desde options.manifest.json y se emiten con el mismo módulo.
  async function loadNexusOptions() {
    const container = document.getElementById("nexusOptionsContainer");
    if (!container || !window.NexusOptions) return;
    try {
      const res = await fetch("options.manifest.json", { cache: "no-cache" });
      if (!res.ok) throw new Error(`HTTP ${res.status}`);
      nexusManifest = await res.json();
      window.NexusOptions.render(nexusManifest, container, {
        channelName: (i) => (channelsData[i] ? channelsData[i].name : ""),
      });
      window.NexusOptions.applyRoles(nexusManifest, deviceRole.value);
      updateLivePreview();
    } catch (err) {
      container.textContent = `No se pudieron cargar las opciones avanzadas: ${err.message}`;
    }
  }
  loadNexusOptions();

  // Initial UI state (board-dependent availability) + preview
  applyBoardCapabilities();
});
