#include "controle.hpp"
#include <mutex>

uint16_t ultimo_ciclo = 0;
uint16_t ciclo_atual = 0;

// ---------------------------------------------------------------------
// Estado do processo e entrega de receitas (servidor web -> tarefa de controle)
// ---------------------------------------------------------------------
// O servidor web roda em um core e a tarefa de controle no outro. Para não
// mexer no vetor "receita" enquanto o controle o lê, a rota /receita só
// deposita a nova receita em "pendente" (protegida por mutex); quem a aplica
// é a própria tarefa de controle, em aplicarReceitaPendente().
volatile bool processo_ativo = false;          // false = forno em repouso (resistência desligada)
unsigned long long id_receita_ativa = 0;       // idReceita (banco) da receita em execução

static std::mutex mtx_receita;
static volatile bool receita_nova = false;
static std::vector<Ponto> receita_pendente;
static unsigned long long ensaio_pendente = 0;
static unsigned long long receita_id_pendente = 0;
static String api_pendente;

void agendarReceita(std::vector<Ponto>& nova, unsigned long long idReceita,
                    unsigned long long idEnsaio, const String& apiBase) {
  std::lock_guard<std::mutex> lock(mtx_receita);
  receita_pendente.swap(nova);                 // "nova" fica com o conteúdo antigo
  receita_id_pendente = idReceita;
  ensaio_pendente = idEnsaio;
  api_pendente = apiBase;
  receita_nova = true;
}

// Chamar a cada volta da tarefa de controle, ANTES de loop_controle().
void aplicarReceitaPendente() {
  if (!receita_nova) return;

  {
    std::lock_guard<std::mutex> lock(mtx_receita);
    receita.swap(receita_pendente);
    id_receita_ativa = receita_id_pendente;
    id_ensaio_medidas = ensaio_pendente;
    api_base_medidas = api_pendente;
    receita_nova = false;
  }

  // Zera o controlador para começar a nova receita do zero
  liga = 0;                                    // força o bloco de inicialização de loop_controle()
  segmento_atual = -1;
  ref = receita.empty() ? 0.0f : receita[0].temperatura;
  u = 0; u_anterior = 0; e = 0; e_anterior = 0;
  alternativa_controle = true;                 // modo rampa
  tempo_ultima_medida_s = (decltype(tempo_ultima_medida_s))-1;  // garante a amostra em t = 0
  envio_medidas_ativo = (id_ensaio_medidas > 0 && api_base_medidas.length() > 0);
  processo_ativo = true;

  Serial.printf("Nova receita aplicada: idReceita=%llu idEnsaio=%llu pontos=%u\n",
                id_receita_ativa, (unsigned long long)id_ensaio_medidas, (unsigned)receita.size());
}

// Para o processo (rota /parar ou fim da receita)
void pararProcesso() {
  processo_ativo = false;
  envio_medidas_ativo = false;
  liga = 0;
  digitalWrite(PINO_RESISTENCIA, LOW);
}

static void enviarMedidaAoBanco(uint32_t tempo_processo_s, float temperatura_ref) {
  if (!envio_medidas_ativo || id_ensaio_medidas == 0 || api_base_medidas.length() == 0) return;
  if (WiFi.status() != WL_CONNECTED) return;

  HTTPClient http;
  http.begin(api_base_medidas + "medida_post.php");
  http.addHeader("Content-Type", "application/json");

  float tempo_minutos = tempo_processo_s / 60.0f;
  String payload = "{\"idEnsaio\":" + String((unsigned long)id_ensaio_medidas);
  payload += ",\"tempo\":" + String(tempo_minutos, 4);
  payload += ",\"temperatura\":" + String(temperatura_ref, 2) + "}";

  int codigo = http.POST(payload);
  if (codigo < 0) {
    Serial.printf("Erro HTTP ao salvar medida: %s\n", http.errorToString(codigo).c_str());
  } else if (codigo >= 300) {
    Serial.printf("Falha ao salvar medida: HTTP %d\n", codigo);
  }
  http.end();
}

void loop_controle(const std::vector<Ponto>& receita) {
  // Sem receita em execução: forno em repouso, resistência desligada
  if (!processo_ativo || receita.size() < 2) {
    digitalWrite(PINO_RESISTENCIA, LOW);
    return;
  }

  float temperatura = 20.0f; //ler_ADC();
  float ref_r = ref;

  if (!liga) {                       // liga direto, sem depender do pino
    liga = 1;
    t_inicio_receita = (horas * 60 * 60) + (minutos * 60) + segundos;
    segmento_atual = -1;
    Serial.print("Forno LIGADO: ");
    if (receita.size() >= 2) {
      double delta_t = receita[1].tempo - receita[0].tempo;
      double delta_T = receita[1].temperatura - receita[0].temperatura;
      double a_coef = (delta_T / delta_t) * 60.0;
      Serial.printf("a=%.1f [°C / min]\n", a_coef);
    }
  }

  if (aux != segundos) {

    if (!alternativa_controle); // para degrau não há ação
    else if (alternativa_controle && !receita.empty()) { // se for rampa, calcula a referencia em cima do tempo
      uint32_t t = (horas * 60 * 60) + (minutos * 60) + segundos - t_inicio_receita; // em segundos desde o início da receita
      size_t n = receita.size();

      if (t < receita[0].tempo) {
        ref = receita[0].temperatura;
      }
      else if (t >= receita[n - 1].tempo) {
        ref = receita[n - 1].temperatura;
      }
      else {
        // acha o segmento i tal que receita[i].tempo <= t < receita[i+1].tempo
        int i = 0;
        while (t >= receita[i + 1].tempo) i++;

        double delta_t = receita[i + 1].tempo - receita[i].tempo;
        double delta_T = receita[i + 1].temperatura - receita[i].temperatura;
        double inclinacao = delta_T / delta_t;

        if (i != segmento_atual) {         // novo ponto: nova rampa
          segmento_atual = i;
          ref = receita[i].temperatura;    // parte exatamente do ponto da receita
        }
        ref += inclinacao;
      }
    }

    // Ruído aplicado à referência desejada (temperatura da medida)
    float ruido_pct = ((float)random(-300,301)/10000.0f); // ruído de até ±3%
    ref_r = ref * (1.0f + ruido_pct);
    temperatura_ultima_medida = ref_r;

    e = ref_r - temperatura;

    u = u_anterior + (alpha * e) + (beta * e_anterior);

    u_anterior = u;
    //e_2_anterior = e_anterior;
    e_anterior = e;

    if (u > 1.0) u = 1.0;
    if (u < 0.01) u = 0.0;
  }
  aux = segundos;

  if (liga) {
    PWM_resistencia(10000, 0.9);
  }

  uint32_t tempo_total =
      ((uint32_t)horas * 3600) +
      ((uint32_t)minutos * 60) +
      segundos;
  uint32_t tempo_processo = tempo_total - t_inicio_receita;

  if (tempo_ultima_medida_s != tempo_processo) {
    tempo_ultima_medida_s = tempo_processo;
    Serial.printf("%lu,%.2f\n",
                  (unsigned long)tempo_processo,
                  temperatura_ultima_medida);
    enviarMedidaAoBanco(tempo_processo, temperatura_ultima_medida);
  }

  // Passou do último ponto: o resfriamento não é parametrizado, então desliga
  // a resistência em vez de segurar a última temperatura indefinidamente.
  if ((double)tempo_processo > receita.back().tempo) {
    pararProcesso();
    Serial.println("Receita concluida. Forno desligado.");
  }

  /* Máquina de estados (desativada no original)
    switch (estadoAtual) {
      case DESLIGADO:
        if (digitalRead(PINO_LIGA) == 1) estadoAtual = AGUARDANDO_SET_POINT;
        break;
      case AGUARDANDO_SET_POINT: {
        int setpoint_temperatura = 0;
        // (original usava scanf; no Arduino use Serial.parseInt())
        if (setpoint_temperatura >= 0) estadoAtual = INICIO_DE_PROCESSO;
        break; }
      case INICIO_DE_PROCESSO:
        if (move_porta(ABRE)) estadoAtual = CARREGAMENTO;
        break;
      case CARREGAMENTO:
        estadoAtual = FORNO_CARREGADO;
        break;
      case FORNO_CARREGADO:
        if (move_porta(FECHA)) estadoAtual = COZIMENTO;
        break;
      case COZIMENTO:
        // liga controle de temperatura + geração de gráficos
        break;
      case FIM_DE_PROCESSO:
        if (move_porta(ABRE)) estadoAtual = DESCARREGAMENTO;
        break;
      case DESCARREGAMENTO:
        estadoAtual = FECHAMENTO_DE_PORTAS;
        break;
      case FECHAMENTO_DE_PORTAS:
        if (move_porta(FECHA)) estadoAtual = AGUARDANDO_SET_POINT;
        break;
    }
    estadoAnterior = estadoAtual;
  */

}

void PWM_resistencia(uint16_t periodo_m, float duty) {
  // Tempo total em ms desde o início
  uint32_t tempo_total_ms = ((uint32_t)horas * 3600 * 1000) + ((uint32_t)minutos * 60 * 1000) + ((uint32_t)segundos * 1000) + milisegundos;

  // Fase dentro do ciclo atual (0 a periodo_m - 1)
  uint16_t fase = tempo_total_ms % periodo_m;

  // Tempo "on" baseado no duty cycle (em ms)
  uint16_t tempo_on = (periodo_m * duty);

  digitalWrite(PINO_RESISTENCIA, (fase < tempo_on) ? HIGH : LOW);

  // Progresso em % do ciclo (debug)
  ciclo_atual = (fase * 100) / periodo_m;
}