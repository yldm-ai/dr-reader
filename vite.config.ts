import { createLogger, defineConfig } from 'vite';
import type { Logger, Plugin } from 'vite';
import { cpSync, createReadStream, existsSync, statSync } from 'node:fs';
import { resolve, sep } from 'node:path';

// MSBuild decodes custom-build output with the OEM code page, so Vite's UTF-8 "✓" shows up as
// "Γ£ô" in Visual Studio builds. CMake sets DR_ASCII_LOG for that build; swap the glyph there.
function asciiLogger(): Logger {
  const logger = createLogger();
  const info = logger.info.bind(logger);
  logger.info = (message, options) => info(message.replaceAll('✓', 'OK'), options);
  return logger;
}

/**
 * pdf.js loads its CMaps (CJK fonts), standard fonts and WebAssembly image decoders (JBIG2 and
 * JPEG 2000, common in scanned books) by URL at run time. They are copied as they are into
 * dist/pdfjs/ (see web/pdf-document.ts) and served from there in development.
 */
function pdfjsAssets(): Plugin {
  const source = resolve('node_modules/pdfjs-dist');
  const folders = ['cmaps', 'standard_fonts', 'wasm', 'iccs'];
  return {
    name: 'dr-pdfjs-assets',
    configureServer(server) {
      server.middlewares.use('/pdfjs', (request, response, next) => {
        const path = resolve(source, decodeURIComponent((request.url ?? '').split('?')[0]).replace(/^[/\\]+/, ''));
        const inside = folders.some(folder => path.startsWith(resolve(source, folder) + sep));
        if (!inside || !existsSync(path) || !statSync(path).isFile()) return next();
        if (path.endsWith('.wasm')) response.setHeader('Content-Type', 'application/wasm');
        createReadStream(path).pipe(response);
      });
    },
    writeBundle(options) {
      const out = resolve(options.dir ?? 'dist', 'pdfjs');
      for (const folder of folders) cpSync(resolve(source, folder), resolve(out, folder), { recursive: true });
    },
  };
}

export default defineConfig({
  root: 'web',
  base: './',
  customLogger: process.env.DR_ASCII_LOG ? asciiLogger() : undefined,
  plugins: [pdfjsAssets()],
  build: {
    // Keep the original SVG as a shared file for the sidebar, About page and favicon.
    assetsInlineLimit: (file) => /[/\\]dr-reader\.svg$/.test(file) ? false : undefined,
    outDir: '../dist',
    emptyOutDir: true,
    target: 'es2022',
    sourcemap: false,
  },
});
