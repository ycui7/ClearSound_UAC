// Light & Dark Pastel Theme manager (Catppuccin Latte / Mocha)
const STORAGE_KEY = "csd_theme";

export function getTheme() {
  const saved = localStorage.getItem(STORAGE_KEY) || "system";
  return saved;
}

export function resolveTheme(mode) {
  if (mode === "light" || mode === "dark") return mode;
  return window.matchMedia("(prefers-color-scheme: dark)").matches ? "dark" : "light";
}

export function applyTheme(mode, onChange) {
  localStorage.setItem(STORAGE_KEY, mode);
  const resolved = resolveTheme(mode);
  document.documentElement.setAttribute("data-theme", resolved);
  if (onChange) onChange(resolved, mode);
}

export function initTheme(onChange) {
  const mode = getTheme();
  applyTheme(mode, onChange);
  window.matchMedia("(prefers-color-scheme: dark)").addEventListener("change", () => {
    if (getTheme() === "system") applyTheme("system", onChange);
  });
  return mode;
}
