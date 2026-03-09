import serial
import serial.tools.list_ports
import threading
import time
import sys
import csv
import os
import win32api, win32process, win32con

from queue import Queue

# ============================================================
# CONFIGURAÇÕES
# ============================================================
RATE_HZ    = 200
DURATION_S = 10
FRAME_SIZE = 12288
BAUD_RATE  = 115200
CSV_OUTPUT = "baro_data.csv"
# ============================================================


def find_esp32_port():
    ports = serial.tools.list_ports.comports()
    for p in ports:
        if "USB" in p.description.upper() or "UART" in p.description.upper() or "CP210" in p.description.upper():
            print(f"  → Porta encontrada automaticamente: {p.device} ({p.description})")
            return p.device
    return None


def verificar_frame(data, frame_size):
    erros = 0
    for i in range(frame_size):
        if data[i] != (i & 0xFF):
            erros += 1
    return erros


def read_exactly(ser, n_bytes, timeout_s=2.0):
    """
    Versão definitiva para Windows: Mantém o timeout fixo para evitar 
    erros de reconfiguração do driver (PermissionError 13).
    """
    # Define o timeout uma única vez se for diferente
    if ser.timeout != timeout_s:
        ser.timeout = timeout_s
    return ser.read(n_bytes)


class BaroTester:
    def __init__(self, ser, rate_hz, duration_s, frame_size):
        self.ser = ser
        
        # --- AJUSTE PARA ESTABILIDADE NO WINDOWS ---
        # Aumentamos o buffer de recepção para 2MB (folga para muitos frames de 12KB)
        # E o de transmissão para garantir que os '$' saiam sem atraso.
        try:
            self.ser.set_buffer_size(rx_size=4096*1024, tx_size=65536)
        except Exception as e:
            print(f"⚠️ Nota: Não foi possível redimensionar buffer (comum em alguns drivers): {e}")
        # -------------------------------------------

        self.rate_hz = rate_hz
        self.period_s = 1.0 / rate_hz
        self.total_frames = int(rate_hz * duration_s)
        self.frame_size = frame_size
        
        self._stop_event = threading.Event()
        self.data_queue = Queue()  
        
        self.frame_count = 0        
        self.frames_processados = 0  
        self.frames_data = []
        self.erros_por_frame = []
        
        self.start_t = 0
        self.last_valid_t = 0

    def _sender(self):
        """Thread Produtora de Gatilhos: Mantém o ritmo fixo (Hard Timing)"""
        next_t = time.perf_counter()
        sent = 0
        while sent < self.total_frames and not self._stop_event.is_set():
            now = time.perf_counter()
            if now >= next_t:
                self.ser.write(b"$")
                sent += 1
                # Incremento rígido para compensar pequenos atrasos do SO
                next_t += self.period_s 
            else:
                # Sleep de alta precisão para não fritar a CPU mas manter o timing
                time.sleep(0.0001)

    def _receiver(self):
        """Thread Produtora: Lê e sincroniza os frames com segurança"""
        buffer_bruto = bytearray()
        
        while self.frame_count < self.total_frames and not self._stop_event.is_set():
            waiting = self.ser.in_waiting
            if waiting > 0:
                chunk = self.ser.read(waiting)
                if chunk:
                    buffer_bruto.extend(chunk)
            else:
                # Em Windows, time.sleep(0) cede a CPU sem o overhead de 1ms+ do sleep comum
                time.sleep(0)

            # --- LÓGICA DE EXTRAÇÃO COM AUTO-SINCRONIA ---
            while len(buffer_bruto) >= self.frame_size:
                # Opcional: Validar se o primeiro byte é 0x00 (início do seu padrão i & 0xFF)
                # Se não for, removemos 1 byte e tentamos realinhar
                if buffer_bruto[0] != 0: 
                    buffer_bruto.pop(0)
                    continue
                
                # Extrai o frame
                frame = bytes(buffer_bruto[:self.frame_size])
                del buffer_bruto[:self.frame_size]
                
                self.frame_count += 1
                self.last_valid_t = time.perf_counter()
                self.data_queue.put(frame)
                
                if self.frame_count >= self.total_frames:
                    break

        # Limpeza final
        time.sleep(0.1)
        final_bits = self.ser.read(self.ser.in_waiting)
        if b"DONE" in final_bits or b"DONE" in buffer_bruto:
             print(f"\n✅ ESP32 sinalizou fim (DONE).")

        self.data_queue.put(None)

    def _processor(self):
        """Thread Consumidora: Faz o trabalho pesado de validação e armazenamento"""
        while True:
            frame = self.data_queue.get()
            if frame is None: # Sinal de parada
                break
            
            # Validação (Função que você já tem definida no script)
            erros = verificar_frame(frame, self.frame_size)
            
            # Armazena na memória para o resumo final e save_csv
            self.frames_data.append(frame)
            self.erros_por_frame.append(erros)
            self.frames_processados += 1
            
            self.data_queue.task_done()

    def run(self):
        self.ser.reset_input_buffer()
        self._stop_event.clear()
        
        tx = threading.Thread(target=self._sender, daemon=True)
        rx = threading.Thread(target=self._receiver, daemon=True)
        proc = threading.Thread(target=self._processor, daemon=True)

        self.start_t = time.perf_counter()
        
        tx.start()
        rx.start()
        proc.start()

        # Espera o envio de todos os '$'
        tx.join() 
        
        # IMPORTANTE: Em vez de dar stop imediato, esperamos o RX terminar 
        # ou atingir um timeout de segurança (ex: 2 segundos após o último $)
        rx.join(timeout=2.0) 
        
        self._stop_event.set() # Garante que as threads parem se o RX deu timeout
        proc.join(timeout=1.0)

        if self.last_valid_t > 0:
            return self.last_valid_t - self.start_t
        return 0

    def resumo_integridade(self):
        total = len(self.erros_por_frame)
        if total == 0:
            print("  Nenhum frame processado.")
            return
        ok = sum(1 for e in self.erros_por_frame if e == 0)
        corrompidos = total - ok
        print(f"\n  Frames Processados : {total}")
        print(f"  Frames íntegros   : {ok}/{total}")
        print(f"  Frames corrompidos: {corrompidos}/{total}")

    def save_csv(self, filepath):
        """Salva os dados coletados no formato CSV original"""
        print(f"\n💾 Salvando {len(self.frames_data)} frames em '{filepath}'...")
        try:
            with open(filepath, "w", newline="") as f:
                writer = csv.writer(f)
                # Cabeçalho
                writer.writerow(["frame_idx", "integridade"] + [f"byte_{i}" for i in range(self.frame_size)])
                
                for idx, (frame, erros) in enumerate(zip(self.frames_data, self.erros_por_frame)):
                    status = "OK" if erros == 0 else f"ERRO_{erros}"
                    # Converte bytes para lista de inteiros para o CSV
                    writer.writerow([idx + 1, status] + list(frame))
            print(f"✅ CSV salvo com sucesso!")
        except Exception as e:
            print(f"❌ Erro ao salvar CSV: {e}")


def main():
    print("=" * 60)
    print("   Baropodômetro ESP32-P4 - Teste de Bandwidth USB")
    print("=" * 60)
    print(f"  Frequência  : {RATE_HZ} Hz")
    print(f"  Duração     : {DURATION_S} s")
    print(f"  Frame size  : {FRAME_SIZE} bytes")
    print(f"  Total frames: {int(RATE_HZ * DURATION_S)}")
    print(f"  Throughput  : {RATE_HZ * FRAME_SIZE / 1024:.1f} KB/s esperado")
    print("=" * 60)

    # Eleva a prioridade do processo no Windows para "High"
    if sys.platform == 'win32':
        handle = win32api.GetCurrentProcess()
        win32process.SetPriorityClass(handle, win32process.HIGH_PRIORITY_CLASS)
        print("🚀 Prioridade do processo definida como ALTA.")

    port = find_esp32_port()
    if port is None:
        port = input("\n⚠️  Porta não detectada. Digite manualmente (ex: COM5): ").strip()

    print(f"\n🔌 Conectando em {port} @ {BAUD_RATE} baud...")
    try:
        # 1. Abre a porta com um timeout base generoso
        ser = serial.Serial(port, BAUD_RATE, timeout=10, write_timeout=5)
        
        # 2. MODIFICAÇÃO VITAL: Aumenta o buffer de recepção (RX) no driver do Windows.
        # Configuramos 1MB (1048576 bytes) para garantir que vários frames de 12KB 
        # possam ser empilhados pelo SO enquanto o Python processa o frame anterior.
        ser.set_buffer_size(rx_size=1048576, tx_size=65536)
        
        # 3. Limpa qualquer lixo residual que possa estar no buffer
        ser.reset_input_buffer()
        ser.reset_output_buffer()
        
    except Exception as e:
        print(f"❌ Erro ao abrir porta: {e}")
        return

    config_msg = f"START|{RATE_HZ}|{DURATION_S}|{BAUD_RATE}|{FRAME_SIZE}\n"
    print(f"📤 Enviando config: {config_msg.strip()}")
    ser.write(config_msg.encode())

    print("⏳ Aguardando READY do ESP32...")
    # Usando a função read_exactly que agora deve ser a versão otimizada
    resp = read_exactly(ser, 5, timeout_s=10.0)
    
    if resp != b"READY":
        print(f"❌ Resposta inesperada: {resp}")
        ser.close()
        return
    print("✅ ESP32 pronto! Iniciando coleta...\n")

    tester = BaroTester(ser, RATE_HZ, DURATION_S, FRAME_SIZE)
    duracao_real = tester.run()

    ser.close()

    print(f"\n\n{'=' * 60}")
    print(f"✅ Coleta finalizada!")
    print(f"⏱️  Tempo real      : {duracao_real:.4f} s")
    print(f"📦 Frames recebidos: {tester.frame_count}/{int(RATE_HZ * DURATION_S)}")
    
    if duracao_real > 0 and tester.frame_count > 0:
        freq_real = tester.frame_count / duracao_real
        throughput = (tester.frame_count * FRAME_SIZE) / duracao_real / 1024
        print(f"📈 Frequência real  : {freq_real:.2f} Hz")
        print(f"🚀 Throughput real  : {throughput:.1f} KB/s")
        taxa = (tester.frame_count / int(RATE_HZ * DURATION_S)) * 100
        print(f"📊 Taxa de sucesso  : {taxa:.1f}%")

    print(f"\n🔍 Integridade dos frames:")
    tester.resumo_integridade()
    print("=" * 60)

    if tester.frame_count > 0:
        tester.save_csv(CSV_OUTPUT)


if __name__ == "__main__":
    main()