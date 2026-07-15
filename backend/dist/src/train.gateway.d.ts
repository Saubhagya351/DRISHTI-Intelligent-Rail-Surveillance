import { OnGatewayConnection, OnGatewayDisconnect } from '@nestjs/websockets';
import { Server, WebSocket } from 'ws';
export declare class TrainGateway implements OnGatewayConnection, OnGatewayDisconnect {
    server: Server;
    private connectedClients;
    private obstacleChecks;
    handleConnection(client: WebSocket): void;
    handleDisconnect(client: WebSocket): void;
    handleMessage(client: WebSocket, data: string): void;
    handleObstacleCheck(payload: any): void;
    private broadcast;
}
