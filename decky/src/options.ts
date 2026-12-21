const wrapper = "./bin/sotr-native/run ";
const command = "%command%";

// Only edit simple arguments, assignments and MangoHud, never shell programs.
function safeArgs(args: string): boolean {
  return !args.includes("sotr-native") && /^(?:[\w./:@=,+ \t-]|"[\w./:@=,+ \t-]*")*$/.test(args);
}

export function launchChange(options: string) {
  if ((options === "" || /^[ \t]*[-+]/.test(options)) && safeArgs(options)) {
    return { enabled: false, next: wrapper + command + (options ? " " + options : "") };
  }

  const match = /^([ \t]*(?:[A-Za-z_]\w*=[\w./:@=,+-]*[ \t]+)*)(.*?)%command%([ \t].*|)$/.exec(options);
  if (!match) return null;
  const [, env, prefix, args] = match;
  if (!safeArgs(args) || env.includes("sotr-native")) return null;

  // Distinguish an explicit bare %command% from an implicit one without saving user settings.
  if (!env && prefix === wrapper) {
    const implicit = args === "" || /^ [ \t]*[-+]/.test(args);
    return { enabled: true, next: implicit ? args.slice(1) : command + args };
  }
  if (!env && prefix === wrapper + " ") {
    return { enabled: true, next: command + args };
  }

  const enabled = prefix.startsWith(wrapper) || prefix.endsWith(wrapper);
  const hud = enabled ? prefix.replace(wrapper, "") : prefix;
  if (hud && !/^mangohud[ \t]+$/.test(hud)) return null;
  const insert = enabled ? "" : wrapper + (!env && !hud ? " " : "");
  return { enabled, next: env + insert + hud + command + args };
}
