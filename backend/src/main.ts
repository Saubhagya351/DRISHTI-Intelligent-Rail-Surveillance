import { NestFactory } from '@nestjs/core';
import { AppModule } from './app.module';
import { WsAdapter } from '@nestjs/platform-ws';

async function bootstrap() {
  const app = await NestFactory.create(AppModule);
  app.useWebSocketAdapter(new WsAdapter(app));
  app.enableCors();
  const server = app.getHttpServer();
  server.on('upgrade', (req: any, socket: any, head: any) => {
    console.log('DEBUG: UPGRADE REQUEST RECEIVED FROM', req.connection?.remoteAddress);
    console.log('HEADERS:', req.headers);
  });
  await app.listen(process.env.PORT ?? 3000, '0.0.0.0');
}
bootstrap();
