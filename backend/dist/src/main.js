"use strict";
Object.defineProperty(exports, "__esModule", { value: true });
const core_1 = require("@nestjs/core");
const app_module_1 = require("./app.module");
const platform_ws_1 = require("@nestjs/platform-ws");
async function bootstrap() {
    const app = await core_1.NestFactory.create(app_module_1.AppModule);
    app.useWebSocketAdapter(new platform_ws_1.WsAdapter(app));
    app.enableCors();
    const server = app.getHttpServer();
    server.on('upgrade', (req, socket, head) => {
        console.log('DEBUG: UPGRADE REQUEST RECEIVED FROM', req.connection?.remoteAddress);
        console.log('HEADERS:', req.headers);
    });
    await app.listen(process.env.PORT ?? 3000, '0.0.0.0');
}
bootstrap();
//# sourceMappingURL=main.js.map