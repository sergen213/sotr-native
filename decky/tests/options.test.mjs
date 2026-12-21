import assert from "node:assert/strict";
import test from "node:test";
import { launchChange } from "../src/options.ts";

const run = "./bin/sotr-native/run";
const command = `${run} %command%`;

test("empty options use the documented Steam command", () => {
  assert.deepEqual(launchChange(""), { enabled: false, next: command });
  assert.deepEqual(launchChange(command), { enabled: true, next: "" });
  assert.deepEqual(launchChange(`${command} profile1`), { enabled: true, next: "%command% profile1" });
});

test("keep MangoHud and game arguments in the Steam command", () => {
  const options = "mangohud %command% -nolauncher";
  const { next } = launchChange(options);
  assert.equal(next, `${run} ${options}`);
  assert.deepEqual(launchChange(`mangohud ${command}`), {
    enabled: true, next: "mangohud %command%",
  });
});

test("disabling restores options exactly, including explicit placeholders", () => {
  for (const original of [
    "-nolauncher", "-benchmark  -foo=3", '  --name="Profile 1"  ',
    "%command%", "%command% -nolauncher", "mangohud %command%",
    "MANGOHUD=1 %command% -benchmark", "A=1 B=2  mangohud\t%command%  -flag ",
  ]) {
    const { enabled, next } = launchChange(original);
    assert.equal(enabled, false, original);
    assert.equal(next.split(run).length, 2, original);
    assert.deepEqual(launchChange(next), { enabled: true, next: original });
  }
});

test("unsupported shell syntax, misplaced wrappers and duplicate commands are not edited", () => {
  for (const options of [
    "sh -c '%command%'", "\"%command%\"", "%COMMAND%", "%command% %command%",
    "%command% ; exit", "-foo && bar", "-foo\n", "-flag $(other)", '-flag "oops',
    "other-wrapper %command%", "mangohud", "A=1", "--arg=%command%",
    `${run} ${command}`, `${run} --direct`, `bin/sotr-native/run %command%`,
    `env ${command}`, `%command% ${run}`, `-flag ${run}`, `--other=${command}`,
  ]) {
    assert.equal(launchChange(options), null, options);
  }
});
