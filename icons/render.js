// Renders icon.svg to the app icons and the Android TV banner: node icons/render.js (needs Playwright).
const { chromium } = require('playwright');
(async () => {
  const b = await chromium.launch(); const p = await b.newPage();
  const fs = require('fs'); const path = require('path'); const dir = __dirname;
  const svg = fs.readFileSync(path.join(dir, 'icon.svg'), 'utf8');
  for (const s of [48,72,96,144,192,512]) {
    await p.setViewportSize({width: s, height: s});
    await p.setContent(`<html><body style="margin:0;background:transparent">${svg.replace('width="512" height="512"', `width="${s}" height="${s}"`)}</body></html>`);
    await p.screenshot({path: path.join(dir, `icon-${s}.png`), omitBackground: true});
  }
  // TV banner 320x180
  await p.setViewportSize({width: 320, height: 180});
  await p.setContent(`<html><body style="margin:0;background:linear-gradient(135deg,#5b3df5,#16b5c9);display:flex;align-items:center;justify-content:center;gap:14px;font-family:sans-serif;color:#fff;height:180px">${svg.replace('width="512" height="512"','width="120" height="120"')}<div style="font-size:26px;font-weight:800;line-height:1.1">PlayRoom VR<br><span style="font-size:18px;font-weight:600">TV screen</span></div></body></html>`);
  await p.screenshot({path: path.join(dir, 'tv-banner.png')});
  await b.close();
})();
