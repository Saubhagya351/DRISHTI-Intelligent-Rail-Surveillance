"use strict";
var __decorate = (this && this.__decorate) || function (decorators, target, key, desc) {
    var c = arguments.length, r = c < 3 ? target : desc === null ? desc = Object.getOwnPropertyDescriptor(target, key) : desc, d;
    if (typeof Reflect === "object" && typeof Reflect.decorate === "function") r = Reflect.decorate(decorators, target, key, desc);
    else for (var i = decorators.length - 1; i >= 0; i--) if (d = decorators[i]) r = (c < 3 ? d(r) : c > 3 ? d(target, key, r) : d(target, key)) || r;
    return c > 3 && r && Object.defineProperty(target, key, r), r;
};
var __metadata = (this && this.__metadata) || function (k, v) {
    if (typeof Reflect === "object" && typeof Reflect.metadata === "function") return Reflect.metadata(k, v);
};
Object.defineProperty(exports, "__esModule", { value: true });
exports.TrainGateway = void 0;
const websockets_1 = require("@nestjs/websockets");
const ws_1 = require("ws");
let TrainGateway = class TrainGateway {
    server;
    connectedClients = new Set();
    obstacleChecks = new Map();
    handleConnection(client) {
        this.connectedClients.add(client);
        console.log('Client connected');
        client.on('message', (data) => {
            this.handleMessage(client, data.toString());
        });
    }
    handleDisconnect(client) {
        this.connectedClients.delete(client);
        console.log('Client disconnected');
    }
    handleMessage(client, data) {
        console.log('Received message:', data);
        let payload;
        try {
            payload = JSON.parse(data);
        }
        catch (e) {
            return;
        }
        if (payload.type === 'obstacle_check') {
            this.handleObstacleCheck(payload);
        }
        else {
            this.broadcast(data, client);
        }
    }
    handleObstacleCheck(payload) {
        const { trainId, distanceCm } = payload;
        const serverTimestamp = Date.now();
        const otherTrainId = trainId === 'A' ? 'B' : 'A';
        const otherCheck = this.obstacleChecks.get(otherTrainId);
        if (otherCheck) {
            if (Math.abs(serverTimestamp - otherCheck.timestamp) < 1000) {
                console.log('TRAIN_DETECTED correlated between A and B!');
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
                this.obstacleChecks.delete('A');
                this.obstacleChecks.delete('B');
                return;
            }
        }
        this.obstacleChecks.set(trainId, { distanceCm, timestamp: serverTimestamp });
    }
    broadcast(data, excludeClient) {
        for (const c of this.connectedClients) {
            if (c !== excludeClient && c.readyState === ws_1.WebSocket.OPEN) {
                c.send(data);
            }
        }
    }
};
exports.TrainGateway = TrainGateway;
__decorate([
    (0, websockets_1.WebSocketServer)(),
    __metadata("design:type", ws_1.Server)
], TrainGateway.prototype, "server", void 0);
exports.TrainGateway = TrainGateway = __decorate([
    (0, websockets_1.WebSocketGateway)({ path: '/', cors: true })
], TrainGateway);
//# sourceMappingURL=train.gateway.js.map