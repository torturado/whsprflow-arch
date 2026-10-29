const { app } = require("electron");
const { join, resolve } = require("node:path");

// Chromium multiplies the Wayland scale by GNOME's text-scaling-factor but
// keeps the window geometry, so the compositor crops every window. GTK reads
// GSettings once while the toolkit starts, before "ready"; afterwards the
// variable is removed again so that processes the app launches, such as the
// browser opened for login, keep the user's settings.
const gsettingsBackend = process.env.GSETTINGS_BACKEND;
process.env.GSETTINGS_BACKEND = "memory";
app.once("ready", () => {
  if (gsettingsBackend === undefined) delete process.env.GSETTINGS_BACKEND;
  else process.env.GSETTINGS_BACKEND = gsettingsBackend;
});

// Profiles default to Electron's userData, ~/.config/Wispr Flow.
if (process.env.WISPR_FLOW_USER_DATA_DIR) {
  app.setPath("userData", resolve(process.env.WISPR_FLOW_USER_DATA_DIR));
}
// The Wayland app id, the X11 class and the portal registration all derive
// from this name, which must match the installed wispr-flow.desktop.
app.setDesktopName("wispr-flow.desktop");

const { linuxIntegration } = require("./.webpack/main/index.js");
require("./linux-platform.cjs").install(linuxIntegration);
require(join(process.resourcesPath, "linux-meeting-audio.cjs")).install(
  linuxIntegration,
);
