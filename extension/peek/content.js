// WinDiaTweaks Peek: a link opens in a card that grows out of where you clicked, over the blurred and
// darkened page. Escape or a click outside closes it; Ctrl+Enter or the expand button opens it as a tab;
// Ctrl+Shift+Enter or the split button opens it in Split View next to this page.
// Settings come from config.json, written by WinDiaTweaks (Dia > Settings > Patches > Peek).
//
// Ideas from lukabirac/peek (the grow-from-the-click animation, a silent bridge inside the preview that
// only speaks when addressed by name) and kenxcomp/popWebUp (the frame's sandbox and header handling).
(() => {
  "use strict";
  const MARK = "wdt-peek:";

  // ---------------------------------------------------------------- inside a Peek
  // The page can't read a frame from another site, and keys pressed in the preview never reach it. The
  // preview's frame is named MARK + token; only that frame (not the web's other iframes) reports its
  // address and passes Escape / Ctrl+Enter up.
  if (window.top !== window) {
    let name = "";
    try {
      name = window.name || "";
    } catch {}
    if (!name.startsWith(MARK)) return;
    const token = name.slice(MARK.length);
    const send = (m) => {
      try {
        window.parent.postMessage({ __wdtPeek: token, ...m }, "*");
      } catch {}
    };
    let last = location.href;
    send({ kind: "url", url: last });
    setInterval(() => {  // pages that change their address without loading (most web apps)
      if (location.href !== last) send({ kind: "url", url: (last = location.href) });
    }, 500);
    addEventListener("keydown", (e) => {
      if (e.key === "Enter" && (e.ctrlKey || e.metaKey)) {
        e.preventDefault();
        send({ kind: e.shiftKey ? "split" : "expand" });
      } else if (e.key === "Escape" && !e.defaultPrevented) {
        send({ kind: "close" });  // unless the page used Escape itself (closing its own menu, say)
      }
    });
    return;
  }

  // ---------------------------------------------------------------- the page you click on
  let cfg = { enabled: false, trigger: "shift", width: 70, height: 90, blur: true, blurRadius: 6, darkness: 25 };
  let pinned = false;
  const refresh = async () => {
    try {
      const r = await fetch(chrome.runtime.getURL("config.json"), { cache: "no-store" });
      if (r.ok) cfg = { ...cfg, ...(await r.json()) };
    } catch {}
    try {
      pinned = !!(await chrome.runtime.sendMessage({ type: "peek-pinned" }))?.pinned;
    } catch {}
  };
  refresh();
  addEventListener("focus", refresh);
  document.addEventListener("visibilitychange", () => document.hidden || refresh());

  const host = (u) => u.hostname.replace(/^www\./, "");

  function linkOf(e) {
    for (const n of e.composedPath()) {
      if (!(n instanceof HTMLAnchorElement) || !n.href) continue;
      if (n.hasAttribute("download")) return null;
      let url;
      try {
        url = new URL(n.href, location.href);
      } catch {
        return null;
      }
      if (!/^https?:$/.test(url.protocol)) return null;
      const here = new URL(location.href);
      if (url.origin === here.origin && url.pathname === here.pathname && url.search === here.search) return null;  // #jump
      return url;
    }
    return null;
  }

  function wanted(e, url) {
    if (!cfg.enabled || e.button !== 0 || e.ctrlKey || e.metaKey || e.altKey) return false;
    if (e.shiftKey) return true;
    if (cfg.trigger === "external") return host(url) !== host(new URL(location.href));
    if (cfg.trigger === "pinned") return pinned;
    return false;
  }

  addEventListener(
    "click",
    (e) => {
      if (peek || splitting) return;
      const url = linkOf(e);
      if (!url || !wanted(e, url)) return;
      e.preventDefault();
      e.stopImmediatePropagation();
      open(url.href, { x: e.clientX, y: e.clientY });
    },
    true
  );

  // ---------------------------------------------------------------- the card
  let peek = null;  // { root, back, card, rail, frame, token, url, at }
  const SVG = "http://www.w3.org/2000/svg";
  function icon(d) {
    const s = document.createElementNS(SVG, "svg");
    s.setAttribute("viewBox", "0 0 16 16");
    s.setAttribute("width", "14");
    s.setAttribute("height", "14");
    const p = document.createElementNS(SVG, "path");
    p.setAttribute("d", d);
    p.setAttribute("fill", "none");
    p.setAttribute("stroke", "currentColor");
    p.setAttribute("stroke-width", "1.6");
    p.setAttribute("stroke-linecap", "round");
    p.setAttribute("stroke-linejoin", "round");
    s.append(p);
    return s;
  }
  const ICON_CLOSE = "M4 4l8 8M12 4l-8 8";
  const ICON_EXPAND = "M9.5 2.5h4v4M13.5 2.5L9 7M6.5 13.5h-4v-4M2.5 13.5L7 9";
  const ICON_SPLIT = "M3 2.5h10a1 1 0 0 1 1 1v9a1 1 0 0 1-1 1H3a1 1 0 0 1-1-1v-9a1 1 0 0 1 1-1zM8 2.5v11";

  // Styles go in through the CSSOM (a constructed sheet), which page content security policies don't block.
  const sheet = new CSSStyleSheet();
  sheet.replaceSync(`
    :host { all: initial; }
    .back { position: fixed; inset: 0; opacity: 0; transition: opacity 140ms ease; }
    .back.on { opacity: 1; }
    .card { position: fixed; overflow: hidden; border-radius: 12px; background: #202020;
            box-shadow: 0 24px 80px rgba(0,0,0,.45), 0 0 0 1px rgba(255,255,255,.08); }
    iframe { width: 100%; height: 100%; border: 0; display: block; background: #fff; }
    .rail { position: fixed; display: flex; flex-direction: column; gap: 6px; opacity: 0; transition: opacity 140ms ease; }
    .rail.on { opacity: 1; }
    button { all: unset; width: 28px; height: 28px; border-radius: 14px; display: grid; place-items: center;
             color: #fff; background: rgba(40,40,40,.85); cursor: pointer;
             box-shadow: 0 2px 10px rgba(0,0,0,.35), 0 0 0 1px rgba(255,255,255,.12); }
    button:hover { background: rgba(70,70,70,.95); }
  `);

  async function open(url, at) {
    const token = Math.random().toString(36).slice(2);
    const W = innerWidth, H = innerHeight;
    const fw = Math.min(95, Math.max(40, +cfg.width || 70)) / 100, fh = Math.min(95, Math.max(50, +cfg.height || 90)) / 100;
    const w = Math.min(W, Math.max(320, Math.round(W * fw))), h = Math.min(H, Math.max(240, Math.round(H * fh)));
    // Centered in the page; the buttons sit beside it.
    const left = Math.round((W - w) / 2), top = Math.max(0, Math.round((H - h) / 2));

    const root = document.createElement("wdt-peek");
    root.style.cssText = "position:fixed;inset:0;z-index:2147483647;";
    const shadow = root.attachShadow({ mode: "closed" });
    shadow.adoptedStyleSheets = [sheet];

    const back = document.createElement("div");
    back.className = "back";
    back.style.background = `rgba(0,0,0,${Math.min(80, Math.max(0, +cfg.darkness || 0)) / 100})`;
    if (cfg.blur && +cfg.blurRadius > 0) back.style.backdropFilter = `blur(${+cfg.blurRadius}px)`;
    back.addEventListener("click", () => close());
    back.addEventListener("wheel", (e) => e.preventDefault(), { passive: false });  // the page stays put

    const card = document.createElement("div");
    card.className = "card";
    Object.assign(card.style, { left: left + "px", top: top + "px", width: w + "px", height: h + "px" });
    // Grows out of the link: the scale's origin is the click point, in the card's own coordinates.
    card.style.transformOrigin = `${at.x - left}px ${at.y - top}px`;

    const frame = document.createElement("iframe");
    frame.name = MARK + token;
    frame.setAttribute("allow", "clipboard-read; clipboard-write; fullscreen; autoplay");
    frame.setAttribute(
      "sandbox",
      "allow-forms allow-scripts allow-same-origin allow-popups allow-popups-to-escape-sandbox " +
        "allow-downloads allow-modals allow-storage-access-by-user-activation allow-presentation"
    );  // no allow-top-navigation: a site can't take over the page you were on
    card.append(frame);

    const rail = document.createElement("div");
    rail.className = "rail";
    // A column of round buttons beside the card's top right corner (inside the card when there's no room).
    const railLeft = W - (left + w) >= 46 ? left + w + 10 : left + w - 38;
    Object.assign(rail.style, { left: railLeft + "px", top: top + (railLeft > left + w ? 0 : 10) + "px" });
    const bSplit = document.createElement("button");
    bSplit.title = "Open in Split View (Ctrl+Shift+Enter)";
    bSplit.append(icon(ICON_SPLIT));
    bSplit.addEventListener("click", () => split());
    const bExpand = document.createElement("button");
    bExpand.title = "Open as a tab (Ctrl+Enter)";
    bExpand.append(icon(ICON_EXPAND));
    bExpand.addEventListener("click", () => expand());
    const bClose = document.createElement("button");
    bClose.title = "Close (Esc)";
    bClose.append(icon(ICON_CLOSE));
    bClose.addEventListener("click", () => close());
    rail.append(bClose, bExpand, bSplit);

    shadow.append(back, card, rail);
    document.documentElement.append(root);
    peek = { root, back, card, rail, frame, token, url, at };

    requestAnimationFrame(() => {
      back.classList.add("on");
      rail.classList.add("on");
    });
    card.animate(
      [
        { transform: "scale(0.04)", opacity: 0.2 },
        { transform: "scale(1)", opacity: 1 },
      ],
      { duration: 170, easing: "cubic-bezier(.2,.9,.25,1)" }
    );

    // Let this tab show sites that refuse frames, then load (the rule must be in place first).
    try {
      await chrome.runtime.sendMessage({ type: "peek-open" });
    } catch {}
    if (peek?.token !== token) return;  // closed meanwhile
    frame.src = url;
    frame.focus();
  }

  function remove(p) {
    p.root.remove();
    chrome.runtime.sendMessage({ type: "peek-close" }).catch(() => {});
  }

  function close() {
    const p = peek;
    if (!p) return;
    peek = null;
    p.back.classList.remove("on");
    p.rail.classList.remove("on");
    const a = p.card.animate(
      [
        { transform: "scale(1)", opacity: 1 },
        { transform: "scale(0.04)", opacity: 0 },
      ],
      { duration: 120, easing: "cubic-bezier(.4,0,.8,.4)", fill: "forwards" }
    );
    a.onfinish = () => remove(p);
  }

  function expand() {
    const p = peek;
    if (!p) return;
    peek = null;
    chrome.runtime.sendMessage({ type: "peek-expand", url: p.url }).catch(() => {});
    p.root.remove();
  }

  // Split View: Dia opens a link Shift+Alt+clicked in a page in a split pane beside it (Arc's
  // Shift+Option+click), but only for a real click: one made by a script opens a new window instead. So
  // the Peek closes, an invisible link covers the page, and the page's title gets a marker for a moment.
  // WinDiaTweaks reads titles from Dia's address field: on seeing the marker it Shift+Alt+clicks the page
  // for real. The cover and the marker go away after that click, or after a few seconds if none comes; any
  // other click on the cover just removes it.
  const SPLIT_MARK = "diatweaks-split \u2063";  // at the front: Dia shortens long titles at the end
  function split() {
    const p = peek;
    if (!p) return;
    peek = null;
    remove(p);
    const a = document.createElement("a");
    a.href = p.url;
    Object.assign(a.style, { position: "fixed", inset: "0", zIndex: "2147483647", opacity: "0", display: "block" });
    const title = document.title;
    let done = false;
    const finish = () => {
      if (done) return;
      done = true;
      splitting = false;
      a.remove();
      if (document.title.startsWith(SPLIT_MARK)) document.title = title;
    };
    a.addEventListener(
      "click",
      (e) => {
        if (!(e.shiftKey && e.altKey)) e.preventDefault();  // not ours: a click on the page, so let it go
        setTimeout(finish, 0);  // Dia acts on the click first
      },
      true
    );
    setTimeout(finish, 4000);
    splitting = true;
    document.documentElement.append(a);
    document.title = SPLIT_MARK + title;
  }
  let splitting = false;

  addEventListener(
    "keydown",
    (e) => {
      if (!peek) return;
      if (e.key === "Escape") {
        e.preventDefault();
        e.stopImmediatePropagation();
        close();
      } else if (e.key === "Enter" && (e.ctrlKey || e.metaKey)) {
        e.preventDefault();
        e.stopImmediatePropagation();
        e.shiftKey ? split() : expand();
      }
    },
    true
  );

  addEventListener("message", (e) => {
    const d = e.data;
    if (!peek || !d || d.__wdtPeek !== peek.token || e.source !== peek.frame.contentWindow) return;
    if (d.kind === "url" && /^https?:/.test(d.url)) peek.url = d.url;
    else if (d.kind === "close") close();
    else if (d.kind === "expand") expand();
    else if (d.kind === "split") split();
  });

  // The page navigated away or was closed under the Peek: drop this tab's framing rule.
  addEventListener("pagehide", () => peek && remove(peek));
})();
