// Run: node --test custom_builder_web/tests/
const { readFileSync } = require("node:fs");
const path = require("node:path");
const test = require("node:test");
const assert = require("node:assert/strict");
const manifest = require("../options.manifest.json");
const NexusOptions = require("../nexus-options.js");
const {
  buildUserPrefs,
  formatPskToCArray,
  sfnarrowFits,
  syncPrimaryChannel,
  LORA_REGIONS,
  MQTT_DEFAULTS,
} = require("../build-prefs.js");

const channel = (name, enabled = true) => ({
  enabled,
  name,
  psk: "AQ==",
  precision: 0,
  uplink: false,
  downlink: false,
});

// What getFormData() returns for an untouched companion form, with the fields the tests care about overridable.
const form = (over = {}) => ({
  device_role: "CLIENT",
  node_preset: "companion",
  lora_region: "EU_868",
  gps_mode: "ENABLED",
  has_screen: true,
  enable_bluetooth: true,
  lora_preset_mode: "modem_preset_long_fast",
  mqtt_enabled: false,
  mqtt_root: "msh/EU_868",
  ...over,
});

// No manifest/nexusOptions: only the form-to-prefs logic is under test.
const ctx = (channels = [channel("A")]) => ({ channels });

test("only the Router profile (id solar_repeater) asks the firmware to allow ROUTER", () => {
  const solar = buildUserPrefs(
    form({ node_preset: "solar_repeater", device_role: "ROUTER" }),
    ctx(),
  );
  assert.equal(solar.USERPREFS_ALLOW_ROUTER_ROLE, "1");
  assert.equal(
    solar.USERPREFS_CONFIG_DEVICE_ROLE,
    "meshtastic_Config_DeviceConfig_Role_ROUTER",
  );
  for (const over of [
    { node_preset: "companion", device_role: "ROUTER" },
    { node_preset: "client_base", device_role: "ROUTER" },
    { node_preset: "client_base", device_role: "CLIENT_BASE" },
    { node_preset: "companion", device_role: "CLIENT_MUTE" },
    { node_preset: "solar_repeater", device_role: "CLIENT" },
    { node_preset: "companion", device_role: "CLIENT" },
  ])
    assert.equal(
      "USERPREFS_ALLOW_ROUTER_ROLE" in buildUserPrefs(form(over), ctx()),
      false,
      JSON.stringify(over),
    );
});

test("MQTT off emits only the switch; on emits the defaults for empty fields", () => {
  const off = buildUserPrefs(form({ mqtt_enabled: false }), ctx());
  assert.equal(off.USERPREFS_MQTT_ENABLED, "0");
  assert.equal(
    Object.keys(off).some(
      (k) => k.startsWith("USERPREFS_MQTT_") && k !== "USERPREFS_MQTT_ENABLED",
    ),
    false,
  );
  const on = buildUserPrefs(form({ mqtt_enabled: true }), ctx());
  assert.equal(on.USERPREFS_MQTT_ADDRESS, MQTT_DEFAULTS.address);
  assert.equal(on.USERPREFS_MQTT_USERNAME, MQTT_DEFAULTS.username);
  assert.equal(on.USERPREFS_MQTT_PASSWORD, MQTT_DEFAULTS.password);
  assert.equal(on.USERPREFS_MQTT_ROOT_TOPIC, "msh/EU_868");
});

test("channel slots count only the enabled channels, in order", () => {
  const prefs = buildUserPrefs(
    form(),
    ctx([channel("A"), channel("B", false), channel("C")]),
  );
  assert.equal(prefs.USERPREFS_CHANNELS_TO_WRITE, "2");
  assert.equal(prefs.USERPREFS_CHANNEL_0_NAME, "A");
  assert.equal(prefs.USERPREFS_CHANNEL_1_NAME, "C");
  assert.equal("USERPREFS_CHANNEL_2_NAME" in prefs, false);
});

test("a bad channel key names the channel instead of falling back to the public key", () => {
  const bad = { ...channel("Oops"), psk: "not a key!" };
  assert.throws(() => buildUserPrefs(form(), ctx([bad])), /Canal "Oops"/);
});

test("the bot's channel mask follows the enabled channels end to end", () => {
  const opt = manifest.options.find((o) => o.labelsFromChannels);
  const nexus = {
    channels: [
      channel("SFNarrow"),
      channel("Test", false),
      channel("Bots"),
      channel("MC:#bot"),
    ],
    nexusManifest: manifest,
    // The page reads checkboxes; here the user ticked rows 2 (Bots) and 3 (MC:#bot).
    nexusOptions: {
      ...NexusOptions,
      readValues: () => ({ [opt.id]: [2, 3] }),
      invalidValues: () => [],
    },
  };
  const prefs = buildUserPrefs(form(), nexus);
  // Rows 2 and 3 are device channels 1 and 2 because row 1 is not written.
  assert.equal(prefs[opt.key], String((1 << 1) | (1 << 2)));
});

test("master key: a predefined name, a byte array, hex or base64; anything else is an error", () => {
  const key = (nexus_master_key) =>
    buildUserPrefs(form({ nexus_master_key }), ctx()).NEXUS_MASTER_KEY_1;
  const array = `{ ${Array(32).fill("0xab").join(", ")} }`;
  assert.match(key("eevee"), /^\{ 0x9a, /);
  assert.equal(key(array), array);
  assert.equal(key("ab".repeat(32)), array);
  assert.equal(key(Buffer.alloc(32, 0xab).toString("base64")), array);
  // It used to be dropped without a word: the node came out with no remote administration.
  assert.throws(() => key("nope"), /Clave de administración remota/);
  assert.throws(() => key("{ 0x01 }"), /debe tener 32/);
});

test("a standard preset removes the fixed SFNarrow radio settings", () => {
  const radio = [
    "BANDWIDTH",
    "SPREAD_FACTOR",
    "CODING_RATE",
    "OVERRIDE_FREQUENCY",
  ];
  const values = (mode) => {
    const prefs = buildUserPrefs(form({ lora_preset_mode: mode }), ctx());
    return radio.map((k) => prefs[`USERPREFS_LORACONFIG_${k}`]);
  };
  // null is what makes the generator delete the key; undefined would leave 869.618 MHz in place.
  assert.deepEqual(values("modem_preset_long_fast"), [null, null, null, null]);
  assert.deepEqual(values("custom_sfnarrow_default"), [
    "62",
    "7",
    "6",
    "869.618",
  ]);
});

test("the region table offers what the form offers, with the band edges of the firmware", () => {
  const read = (p) => readFileSync(path.join(__dirname, "..", p), "utf8");
  const select = read("builder.html").match(
    /<select id="loraRegion"[\s\S]*?<\/select>/,
  )[0];
  const offered = [...select.matchAll(/value="(\w+)"/g)].map((m) => m[1]);
  assert.deepEqual(Object.keys(LORA_REGIONS).sort(), offered.sort());
  const firmware = read("../src/mesh/RadioInterface.cpp");
  for (const [name, [start, end]] of Object.entries(LORA_REGIONS)) {
    const def = firmware.match(
      new RegExp(`RDEF\\(${name}, ([\\d.]+)f, ([\\d.]+)f,`),
    );
    assert.deepEqual([Number(def[1]), Number(def[2])], [start, end], name);
  }
});

test("SFNarrow is only built for a region that contains its frequency", () => {
  const build = (lora_region, over = {}) =>
    buildUserPrefs(
      form({
        lora_region,
        lora_preset_mode: "custom_sfnarrow_default",
        ...over,
      }),
      ctx(),
    );
  assert.equal(
    build("EU_868").USERPREFS_LORACONFIG_OVERRIDE_FREQUENCY,
    "869.618",
  );
  for (const region of ["US", "EU_433", "ANZ", "LORA_24"]) {
    assert.equal(sfnarrowFits(region), false, region);
    assert.throws(() => build(region), /869\.618 MHz .* no cabe en la región/);
    build(region, { lora_preset_mode: "modem_preset_long_fast" });
  }
});

test("a custom frequency must fit the region with its whole bandwidth", () => {
  const build = (lora_override_freq, lora_bandwidth, over = {}) =>
    buildUserPrefs(
      form({
        lora_preset_mode: "custom",
        lora_override_freq,
        lora_bandwidth,
        ...over,
      }),
      ctx(),
    );
  build("869.525", "250"); // fills the band edge to edge
  assert.throws(() => build("869.618", "125"), /no cabe/);
  assert.throws(() => build("0", "500"), /no caben/);
  build("0", "62", { lora_channel_num: "4" });
  assert.throws(
    () => build("0", "62", { lora_channel_num: "5" }),
    /solo tiene 4/,
  );
});

test("form numbers are checked and reach the compiler in plain decimal", () => {
  const build = (over) =>
    buildUserPrefs(form({ lora_preset_mode: "custom", ...over }), ctx());
  // A leading zero makes an octal literal in C++: 022 is 18.
  assert.equal(
    build({ lora_tx_power: "022" }).USERPREFS_LORACONFIG_TX_POWER,
    "22",
  );
  const place = build({ fixed_latitude: "041.50", fixed_longitude: "-1e-7" });
  assert.equal(place.USERPREFS_FIXED_GPS_LAT, "41.5");
  assert.equal(place.USERPREFS_FIXED_GPS_LON, "-0.0000001");
  for (const [over, message] of [
    [{ lora_hop_limit: "12" }, /Límite de saltos/],
    [{ lora_hop_limit: "2.5" }, /entero/],
    [{ lora_tx_power: "31" }, /Potencia/],
    [{ lora_spread_factor: "13" }, /dispersión/],
    [{ lora_coding_rate: "4" }, /Corrección/],
    [{ fixed_latitude: "412", fixed_longitude: "2" }, /Latitud/],
    [{ fixed_latitude: "41", fixed_longitude: "181" }, /Longitud/],
    [{ fixed_latitude: "41" }, /faltan/],
  ])
    assert.throws(() => build(over), message, JSON.stringify(over));
});

test("with every channel off the build is refused instead of getting the default five", () => {
  assert.throws(
    () => buildUserPrefs(form(), ctx([channel("A", false)])),
    /al menos un canal/,
  );
});

test("a standard preset blanks the untouched primary, and SFNarrow brings it back", () => {
  const primary = channel("SFNarrow");
  assert.equal(syncPrimaryChannel(primary, "modem_preset_long_fast"), true);
  assert.equal(primary.name, "");
  assert.equal(
    buildUserPrefs(form(), ctx([primary])).USERPREFS_CHANNEL_0_NAME,
    "",
  );
  assert.equal(syncPrimaryChannel(primary, "modem_preset_short_fast"), false);
  assert.equal(syncPrimaryChannel(primary, "custom_sfnarrow_default"), true);
  assert.equal(primary.name, "SFNarrow");

  // What the user typed stays: another name, another key, or a name left empty on purpose.
  for (const mine of [channel("Mine"), { ...channel("SFNarrow"), psk: "Ag==" }])
    assert.equal(syncPrimaryChannel(mine, "modem_preset_long_fast"), false);
  assert.equal(
    syncPrimaryChannel(channel(""), "custom_sfnarrow_default"),
    false,
  );
});

test("names are cut by bytes without splitting a character", () => {
  const prefs = buildUserPrefs(
    form({ owner_long_name: "ñ".repeat(13), owner_short_name: "JOSÉ" }),
    ctx([channel("Peñíscola ñ")]),
  );
  assert.equal(prefs.USERPREFS_CONFIG_OWNER_LONG_NAME, "ñ".repeat(12));
  assert.equal(prefs.USERPREFS_CONFIG_OWNER_SHORT_NAME, "JOS");
  assert.equal(prefs.USERPREFS_CHANNEL_0_NAME, "Peñíscola");
});

test("formatPskToCArray: index, hex, base64 and rejects", () => {
  assert.equal(formatPskToCArray(""), "{ 0x01 }");
  assert.equal(formatPskToCArray("2"), "{ 0x02 }");
  assert.equal(formatPskToCArray("AQ=="), "{ 0x01 }");
  assert.equal(formatPskToCArray("00".repeat(16)).split(",").length, 16);
  assert.throws(() => formatPskToCArray("256"), /no cabe en un byte/);
  assert.throws(() => formatPskToCArray("AAAA"), /debe tener 1, 16 o 32/);
  assert.throws(() => formatPskToCArray("{ 1, 2 }"), /0x/);
});
