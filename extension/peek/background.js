// WinDiaTweaks Peek: the parts a page can't do itself.
//
// - While a tab shows a Peek, sites inside that tab's frames may be shown even if they ask not to be
//   framed (X-Frame-Options / CSP frame-ancestors). The rule is a session rule for that one tab only and
//   is removed when the Peek closes (popWebUp removes these headers everywhere, always; this doesn't).
// - Opening the Peek as a real tab, next to the one it came from.
// - Telling a page whether its tab is pinned (for the "links in pinned tabs" trigger).

const ruleId = (tabId) => 100000 + (tabId % 900000);

async function allowFraming(tabId, on) {
  const id = ruleId(tabId);
  const addRules = on
    ? [
        {
          id,
          priority: 1,
          action: {
            type: "modifyHeaders",
            responseHeaders: [
              { header: "x-frame-options", operation: "remove" },
              { header: "content-security-policy", operation: "remove" },
              { header: "content-security-policy-report-only", operation: "remove" },
            ],
          },
          condition: { resourceTypes: ["sub_frame"], tabIds: [tabId] },
        },
      ]
    : [];
  await chrome.declarativeNetRequest.updateSessionRules({ removeRuleIds: [id], addRules });
}

chrome.runtime.onMessage.addListener((msg, sender, reply) => {
  const tab = sender.tab;
  if (!tab) return;
  (async () => {
    switch (msg.type) {
      case "peek-open":
        await allowFraming(tab.id, true);
        reply({ ok: true });
        break;
      case "peek-close":
        await allowFraming(tab.id, false);
        reply({ ok: true });
        break;
      case "peek-expand":
        await allowFraming(tab.id, false);
        await chrome.tabs.create({ url: msg.url, index: tab.index + 1, openerTabId: tab.id, active: true });
        reply({ ok: true });
        break;
      case "peek-pinned":
        reply({ pinned: !!tab.pinned });
        break;
      default:
        reply({});
    }
  })();
  return true; // replies asynchronously
});

// A tab closed or navigated away while its Peek was open: drop its rule.
chrome.tabs.onRemoved.addListener((tabId) => allowFraming(tabId, false).catch(() => {}));
