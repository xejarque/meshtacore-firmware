// Run: node --test custom_builder_web/tests/
const test = require("node:test");
const assert = require("node:assert/strict");
const NodeProfiles = require("../node-profiles.js");

const SCREEN_FLAGS = [
  "-DMESHTASTIC_EXCLUDE_SCREEN=1",
  "-DMESHTASTIC_EXCLUDE_DISPLAY=1",
];

test("the three profiles carry the role of their use case", () => {
  const roles = Object.fromEntries(
    Object.entries(NodeProfiles.PROFILES).map(([id, p]) => [id, p.role]),
  );
  assert.deepEqual(roles, {
    companion: "CLIENT_MUTE",
    client_base: "CLIENT_BASE",
    solar_repeater: "ROUTER",
  });
});

test("every profile id matches its table key", () => {
  for (const [key, profile] of Object.entries(NodeProfiles.PROFILES))
    assert.equal(profile.id, key);
});

test("an unknown or empty id falls back to the default profile", () => {
  for (const bad of ["", undefined, null, "router", "__proto__", "toString"])
    assert.equal(NodeProfiles.normalizeProfileId(bad), "companion");
  assert.equal(NodeProfiles.normalizeProfileId("client_base"), "client_base");
});

test("only Router (id solar_repeater) may run the ROUTER role", () => {
  assert.equal(NodeProfiles.allowsRouterRole("solar_repeater"), true);
  assert.equal(NodeProfiles.allowsRouterRole("client_base"), false);
  assert.equal(NodeProfiles.allowsRouterRole("companion"), false);
  assert.equal(NodeProfiles.allowsRouterRole("nonsense"), false);
});

test("Companion with screen and GPS adds no build flags", () => {
  assert.deepEqual(
    NodeProfiles.buildFlags("companion", {
      hasScreen: true,
      includeGps: "yes",
    }),
    [],
  );
});

test("Companion without GPS drops only the GPS stack", () => {
  assert.deepEqual(
    NodeProfiles.buildFlags("companion", { hasScreen: true, includeGps: "no" }),
    ["-DMESHTASTIC_EXCLUDE_GPS=1"],
  );
});

test("Client Base without screen and GPS drops screen and GPS but keeps the full firmware", () => {
  const flags = NodeProfiles.buildFlags("client_base", {
    hasScreen: false,
    includeGps: "no",
  });
  assert.deepEqual(flags, [...SCREEN_FLAGS, "-DMESHTASTIC_EXCLUDE_GPS=1"]);
});

test("Router always gets the lean firmware flags, whatever the screen setting", () => {
  for (const hasScreen of [true, false]) {
    const flags = NodeProfiles.buildFlags("solar_repeater", {
      hasScreen,
      includeGps: "yes",
    });
    for (const f of [
      ...SCREEN_FLAGS,
      "-DMESHTASTIC_ENABLE_MESHCORE_COMPANION=0",
      "-DNEXUS_INCLUDE_FIREWALL=1",
    ])
      assert.ok(flags.includes(f), f);
    assert.equal(flags.includes("-DMESHTASTIC_EXCLUDE_GPS=1"), false);
  }
});

test("Router with no GPS adds the GPS exclusion on top", () => {
  const flags = NodeProfiles.buildFlags("solar_repeater", {
    hasScreen: false,
    includeGps: "no",
  });
  assert.ok(flags.includes("-DMESHTASTIC_EXCLUDE_GPS=1"));
});

test("a fixed position keeps the GPS code in: without it nothing broadcasts the position", () => {
  for (const id of ["companion", "client_base", "solar_repeater"]) {
    const flags = NodeProfiles.buildFlags(id, {
      hasScreen: false,
      includeGps: "no",
      fixedPosition: true,
    });
    assert.equal(flags.includes("-DMESHTASTIC_EXCLUDE_GPS=1"), false, id);
  }
});

test("only Router is lean: the other two keep MeshCore companion and the default firewall", () => {
  for (const id of ["companion", "client_base"])
    for (const hasScreen of [true, false])
      assert.equal(
        NodeProfiles.buildFlags(id, { hasScreen, includeGps: "yes" }).some(
          (f) => f.includes("MESHCORE_COMPANION") || f.includes("FIREWALL"),
        ),
        false,
        `${id} screen=${hasScreen}`,
      );
});

const PLAIN = "nrf52_promicro_diy_sx1262";
const HEADLESS = "nrf52_promicro_diy_sx1262-noscreen";
const TCXO = "nrf52_promicro_diy_tcxo";

test("the ProMicro SX1262 goes headless only without screen and with the SX1262-only driver", () => {
  const r = NodeProfiles.resolveBoard;
  assert.equal(r(PLAIN, { hasScreen: false, radioDriver: "sx1262" }), HEADLESS);
  assert.equal(r(PLAIN, { hasScreen: true, radioDriver: "sx1262" }), PLAIN);
  assert.equal(r(PLAIN, { hasScreen: false, radioDriver: "all" }), PLAIN);
  assert.equal(r(PLAIN, { hasScreen: true, radioDriver: "all" }), PLAIN);
});

test("going Companion -> Client Base -> Companion gives the chosen ProMicro board back", () => {
  const board = (id, radioDriver = "sx1262") =>
    NodeProfiles.resolveBoard(PLAIN, {
      hasScreen: NodeProfiles.getProfile(id).hasScreen,
      radioDriver,
    });
  assert.equal(board("companion"), PLAIN);
  assert.equal(board("client_base"), HEADLESS);
  assert.equal(board("companion"), PLAIN);
});

test("a board chosen by hand is respected with any profile: the headless board can be a Companion", () => {
  for (const id of Object.keys(NodeProfiles.PROFILES))
    for (const radioDriver of ["sx1262", "all"])
      assert.equal(
        NodeProfiles.resolveBoard(HEADLESS, {
          hasScreen: NodeProfiles.getProfile(id).hasScreen,
          radioDriver,
        }),
        HEADLESS,
        `${id} ${radioDriver}`,
      );
});

test("only the headless ProMicro board is known to have no screen", () => {
  assert.equal(NodeProfiles.isScreenlessBoard(HEADLESS), true);
  for (const board of [PLAIN, TCXO, "heltec-v3", "custom"])
    assert.equal(NodeProfiles.isScreenlessBoard(board), false, board);
});

test("the TCXO board and any other board are never replaced", () => {
  for (const board of [TCXO, "heltec-v3", "custom"])
    for (const hasScreen of [true, false])
      for (const radioDriver of ["sx1262", "all"])
        assert.equal(
          NodeProfiles.resolveBoard(board, { hasScreen, radioDriver }),
          board,
        );
});
