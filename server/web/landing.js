// The landing page works without this. It adds what depends on the server and the visitor:
// real download links, the signed-in link, and looking around the hero with the pointer.

if (localStorage.getItem("rc.refresh")) {
  const account = document.getElementById("navAccount");
  account.textContent = "Your devices";
  account.href = "/account";
}

fetch("/api/v1/info")
  .then((r) => (r.ok ? r.json() : {}))
  .then((info) => {
    const foot = document.getElementById("footLinks");
    // Only absolute http(s) operator links become href values (R11 D11-01).
    const safeHref = (u) => {
      try {
        const raw = String(u ?? "").trim();
        if (!/^https?:\/\//i.test(raw)) return "";
        const x = new URL(raw);
        return x.protocol === "http:" || x.protocol === "https:" ? x.href : "";
      } catch { return ""; }
    };
    const link = (text, href) => {
      const a = document.createElement("a");
      a.textContent = text;
      a.href = href;
      foot.append(a);
    };
    const privacy = safeHref(info.privacyUrl);
    const terms = safeHref(info.termsUrl);
    const imprint = safeHref(info.imprintUrl);
    const download = safeHref(info.downloadUrl);
    if (privacy) link("Privacy", privacy);
    if (terms) link("Terms", terms);
    if (imprint) link("Legal notice", imprint);
    if (download) {
      document.getElementById("notYet").hidden = true;
      document.querySelectorAll("[data-download]").forEach((a) => (a.href = download));
      let isGithub = false;
      try {
        const host = new URL(download).hostname.toLowerCase();
        isGithub = host === "github.com" || host.endsWith(".github.com");
      } catch {}
      if (isGithub) {
        const repo = download.replace(/\/releases.*$/, "");
        const nav = document.getElementById("navSource");
        nav.href = repo;
        nav.hidden = false;
        const open = document.getElementById("openSource");
        open.querySelector("a").href = repo;
        open.hidden = false;
      }
    }
  })
  .catch(() => {});

// Moving the pointer turns your head a little, as it would in the headset.
const reduced = matchMedia("(prefers-reduced-motion: reduce)").matches;
if (!reduced && matchMedia("(pointer: fine)").matches) {
  const world = document.getElementById("world");
  addEventListener("pointermove", (e) => {
    world.style.setProperty("--look-x", ((e.clientX / innerWidth - 0.5) * 2).toFixed(3));
    world.style.setProperty("--look-y", ((e.clientY / innerHeight - 0.5) * 2).toFixed(3));
  }, { passive: true });
}
