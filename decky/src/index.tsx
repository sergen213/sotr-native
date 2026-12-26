import { callable, definePlugin } from "@decky/api";
import { ButtonItem, PanelSection, PanelSectionRow, ToggleField } from "@decky/ui";
import { useEffect, useState } from "react";
import { launchChange } from "./options";

const appId = 750920;
const install = callable<[], string>("install");
const manual = "Open the game’s Properties → General → Launch Options. Save your options before editing. With the companion installed, add or remove ./bin/sotr-native/run before %command%.";

async function bounded<T>(task: Promise<T>, ms: number, error: string): Promise<T> {
  const timeout = Promise.withResolvers<never>();
  const timer = window.setTimeout(() => timeout.reject(new Error(error)), ms);
  try {
    return await Promise.race([task, timeout.promise]);
  } finally {
    window.clearTimeout(timer);
  }
}

async function readOptions(expected?: string) {
  const { promise, resolve } = Promise.withResolvers<string>();
  const registration = SteamClient.Apps.RegisterForAppDetails(appId, details => {
    if (typeof details?.strLaunchOptions !== "string") return;
    if (details.unAppID !== undefined && details.unAppID !== appId) return;
    const value = details.strLaunchOptions;
    if (expected === undefined || value === expected) resolve(value);
  });
  try {
    return await bounded(promise, 5000, `Steam didn’t confirm Launch Options. ${manual}`);
  } finally {
    registration.unregister();
  }
}

type Ready = { options: string; enabled: boolean; next: string };

async function changeOptions(previous?: Ready): Promise<Ready> {
  if (typeof window.SteamClient?.Apps?.SetAppLaunchOptions !== "function" ||
      typeof window.SteamClient?.Apps?.RegisterForAppDetails !== "function") {
    throw new Error(`Steam controls unavailable. ${manual}`);
  }
  let options = await readOptions();
  if (previous) {
    const changed = "Launch Options changed in Steam. Check them before trying again.";
    if (options !== previous.options) throw new Error(changed);
    if (!previous.enabled) {
      const error = await bounded(install(), 190000, "Installer didn’t respond. Launch Options were not changed.");
      if (error !== "") throw new Error(error || "Installation failed.");
      if (await readOptions() !== options) throw new Error(changed);
    }
    SteamClient.Apps.SetAppLaunchOptions(appId, previous.next);
    options = await readOptions(previous.next);
  }
  const change = launchChange(options);
  if (!change) throw new Error(`Custom command not recognized. ${manual}`);
  return { options, ...change };
}

// Closing and reopening Quick Access must not start a second installation.
let pending: Promise<Ready> | undefined;

function QuickAccess() {
  const [ready, setReady] = useState<Ready>();
  const [error, setError] = useState("");
  const [status, setStatus] = useState("Reading Launch Options…");

  async function refresh(previous?: Ready) {
    setError("");
    setReady(undefined);
    setStatus(!previous ? "Reading Launch Options…" : previous.enabled ? "Disabling…" : "Installing and enabling…");
    try {
      pending ??= changeOptions(previous).finally(() => { pending = undefined; });
      setReady(await pending);
    } catch (reason) {
      setError(reason instanceof Error && reason.message ? reason.message : "Couldn’t reach Decky or Steam. Try again.");
    }
  }

  useEffect(() => { void refresh(); }, []);

  return (
    <PanelSection title="Shadow of the Tomb Raider">
      <PanelSectionRow>
        {ready ? (
          <ToggleField
            label="Use SOTR Native"
            description={ready.enabled
              ? "Applies on launch. Turning off keeps the installed files."
              : "Close the game first. Installs the companion and updates Launch Options for the Linux version only."}
            checked={ready.enabled}
            onChange={checked => { if (checked !== ready.enabled) void refresh(ready); }}
          />
        ) : error ? (
          <ButtonItem layout="below" description={<span role="alert">{error}</span>} onClick={() => void refresh()}>
            Check again
          </ButtonItem>
        ) : <div role="status">{status}</div>}
      </PanelSectionRow>
    </PanelSection>
  );
}

export default definePlugin(() => ({
  name: "SOTR Native",
  content: <QuickAccess />,
  icon: (
    <svg viewBox="0 0 24 24" width="1em" height="1em" fill="currentColor" aria-hidden="true">
      <path fillRule="evenodd" d="M1 20 10 3l5 9 3-5 5 13H1Zm6-7 3-5 3 5-3-1-3 1Z" />
    </svg>
  ),
}));
