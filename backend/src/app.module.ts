import { Module } from '@nestjs/common';
import { AppController } from './app.controller';
import { AppService } from './app.service';
import { TrainGateway } from './train.gateway';

@Module({
  imports: [],
  controllers: [AppController],
  providers: [AppService, TrainGateway],
})
export class AppModule {}
