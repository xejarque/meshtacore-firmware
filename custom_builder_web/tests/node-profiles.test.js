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
    NodeProfiles.buildFlags("companion", { hasScreen: true, includeGps: "yes" }),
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
