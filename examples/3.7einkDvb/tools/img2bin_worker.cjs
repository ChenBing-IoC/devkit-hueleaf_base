'use strict';
const fs = require('fs');
const path = require('path');

const pipelinePath = path.resolve(
  __dirname,
  '../main/web_server/www/eink_pipeline.js'
);
const Pipeline = require(pipelinePath);

function parseArgs(argv) {
  const opts = {
    rotate: 0,
    style: 'photo',
    quality: 'best',
    denoise: 'balanced',
    gray: false,
  };
  for (let i = 2; i < argv.length; i += 2) {
    const k = argv[i];
    const v = argv[i + 1];
    if (k === '--rotate') opts.rotate = Number(v);
    else if (k === '--style') opts.style = v;
    else if (k === '--quality') opts.quality = v;
    else if (k === '--denoise') opts.denoise = v;
    else if (k === '--gray') opts.gray = v === '1' || v === 'true';
  }
  return opts;
}

(async () => {
  const opts = parseArgs(process.argv);
  Pipeline.setPanelRotation(opts.rotate);
  const { width, height } = opts.rotate % 180
    ? { width: 720, height: 480 }
    : { width: 480, height: 720 };
  const expected = width * height * 4;

  const chunks = [];
  for await (const chunk of process.stdin) {
    chunks.push(chunk);
  }
  const buf = Buffer.concat(chunks);
  if (buf.length !== expected) {
    console.error(`Expected ${expected} RGBA bytes, got ${buf.length}`);
    process.exit(2);
  }

  const rgba = new Uint8ClampedArray(buf.buffer, buf.byteOffset, buf.byteLength);
  const { ids } = await Pipeline.quantizeAsync(rgba, {
    gray: opts.gray,
    quality: opts.quality,
    style: opts.style,
    denoise: opts.denoise,
  });
  const frame = Pipeline.makeFrame(ids, opts.quality);
  process.stdout.write(Buffer.from(frame.body));
})().catch((err) => {
  console.error(err);
  process.exit(1);
});
