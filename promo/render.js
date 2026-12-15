// 渲染 promo 海报：HTML → PNG
// 用法：node render.js            （在 promo 目录下运行）
const path = require('node:path');
const { chromium } = require('playwright');

const JOBS = [
  { html: 'poster-2.5.0-douyin.html', out: 'AnyCloud-2.5.0-poster-douyin.png', w: 1440, h: 2560 },
  { html: 'poster-2.5.0-landscape.html', out: 'AnyCloud-2.5.0-poster-landscape.png', w: 1920, h: 1080 },
  { html: 'poster-all-douyin.html', out: 'AnyCloud-all-poster-douyin.png', w: 1440, h: 3800 },
  { html: 'poster-all-landscape.html', out: 'AnyCloud-all-poster-landscape.png', w: 1920, h: 1080 },
];

(async () => {
  const browser = await chromium.launch();
  const dir = __dirname;
  for (const job of JOBS) {
    const page = await browser.newPage({
      viewport: { width: job.w, height: job.h },
      deviceScaleFactor: 1,
    });
    await page.goto('file://' + path.join(dir, job.html), { waitUntil: 'load' });
    await page.evaluate(() => document.fonts.ready);
    await page.screenshot({ path: path.join(dir, job.out), clip: { x: 0, y: 0, width: job.w, height: job.h } });
    await page.close();
    console.log('渲染完成:', job.out);
  }
  await browser.close();
})();