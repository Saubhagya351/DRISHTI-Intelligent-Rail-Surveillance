import {
  WebSocketGateway,
  WebSocketServer,
  OnGatewayConnection,
  OnGatewayDisconnect,
} from '@nestjs/websockets';
import { Server, WebSocket } from 'ws';

@WebSocketGateway({ path: '/', cors: true })
export class TrainGateway implements OnGatewayConnection, OnGatewayDisconnect {
  @WebSocketServer()
  server: Server;

  private connectedClients: Set<WebSocket> = new Set();
  private obstacleChecks = new Map<string, { distanceCm: number, timestamp: number }>();

  handleConnection(client: WebSocket) {
    this.connectedClients.add(client);
    console.log('Client connected');
    
    // With raw WS adapter in NestJS, we need to bind the message listener directly
    // to handle arbitrary JSON payloads not formatted exactly for Nest's pattern.
    client.on('message', (data: Buffer) => {
      this.handleMessage(client, data.toString());
    });
  }

  handleDisconnect(client: WebSocket) {
    this.connectedClients.delete(client);
    console.log('Client disconnected');
  }

  handleMessage(client: WebSocket, data: string) {
    console.log('Received message:', data);
    let payload: any;
    try {
      payload = JSON.parse(data);
    } catch (e) {
      return;
    }

    if (payload.type === 'obstacle_check') {
      this.handleObstacleCheck(payload);
    } else {
      // Telemetry or dashboard command
      // Broadcast to other clients (e.g. dashboard)
      this.broadcast(data, client);
    }
  }

  handleObstacleCheck(payload: any) {
    const { trainId, distanceCm } = payload;
    const serverTimestamp = Date.now();
    
    // Check if the other train has a recent check
    const otherTrainId = trainId === 'A' ? 'B' : 'A';
    const otherCheck = this.obstacleChecks.get(otherTrainId);

    if (otherCheck) {
      // Correlation logic: check time difference (e.g. within 1 second)
      if (Math.abs(serverTimestamp - otherCheck.timestamp) < 1000) {
        console.log('TRAIN_DETECTED correlated between A and B!');
        
        // Notify both trains
        const confirmMsgA = JSON.stringify({
          command: 'TRAIN_CONFIRMED',
          targetTrain: 'A'
        });
        const confirmMsgB = JSON.stringify({
          command: 'TRAIN_CONFIRMED',
          targetTrain: 'B'
        });
        
        this.broadcast(confirmMsgA);
        this.broadcast(confirmMsgB);
        
        // Clear checks
        this.obstacleChecks.delete('A');
        this.obstacleChecks.delete('B');
        return;
      }
    }
    
    // Store current check
    this.obstacleChecks.set(trainId, { distanceCm, timestamp: serverTimestamp });
  }

  private broadcast(data: string, excludeClient?: WebSocket) {
    for (const c of this.connectedClients) {
      if (c !== excludeClient && c.readyState === WebSocket.OPEN) {
        c.send(data);
      }
    }
  }
}
