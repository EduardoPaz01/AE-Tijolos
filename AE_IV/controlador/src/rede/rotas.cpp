#include "rotas.hpp"
// ---------------------------------------------------------------------
// Rotas
// ---------------------------------------------------------------------
// "/" entrega sempre a página do forno (app_html), tanto pela rede própria
// do ESP32 (AP) quanto pela rede do roteador (IP/forno.local).

void handleRoot() { 
    server.send_P(200, "text/html; charset=utf-8", app_html); 
}

void handleAppCss() { 
    server.send_P(200, "text/css; charset=utf-8", app_css); 
}

void handleAppJs() { 
    server.send_P(200, "application/javascript; charset=utf-8", app_js); 
}

void handleCor() {
  if (!server.hasArg("cor")) {
    server.send(400, "text/plain", "Parametro 'cor' ausente");
    return;
  }
  if (!aplicarCor(server.arg("cor"))) {
    server.send(400, "text/plain", "Cor invalida");
    return;
  }
  server.send(200, "text/plain", "ok");
}

void handleMultiplicar() {
  if (!server.hasArg("valor")) {
    server.send(400, "text/plain", "Parametro 'valor' ausente");
    return;
  }
  float valor = server.arg("valor").toFloat();
  float resultado = valor * 2;
  server.send(200, "text/plain", String(resultado));
  Serial.printf("Valor recebido: %g -> Resultado: %g\n", valor, resultado);
}

void handleRedes() {
  if (server.hasArg("atualizar")) iniciarScan();
  String j = "{\"escaneando\":";
  j += escaneando ? "true" : "false";
  j += ",\"redes\":" + redesJson + "}";
  server.send(200, "application/json", j);
}

void handleConectar() {
  if (!server.hasArg("ssid")) {
    server.send(400, "text/plain", "Parametro 'ssid' ausente");
    return;
  }
  String s = server.arg("ssid");
  String p = server.arg("senha");

  if (s.length() == 0 || s.length() > 32) {
    server.send(400, "text/plain", "Nome de rede invalido");
    return;
  }
  if (p.length() > 0 && (p.length() < 8 || p.length() > 63)) {
    server.send(400, "text/plain", "Senha deve ter de 8 a 63 caracteres");
    return;
  }
  if (estado == CONECTANDO) {
    server.send(409, "text/plain", "Ja existe uma tentativa em andamento");
    return;
  }

  server.send(200, "text/plain", "ok");          // responde ANTES de mexer no Wi-Fi
  iniciarConexao(s, p);
}

void handleStatus() {
  const char* e = "ocioso";
  if (estado == CONECTANDO) e = "conectando";
  else if (estado == CONECTADO) e = "conectado";
  else if (estado == FALHA) e = "falha";

  String j = "{\"estado\":\"" + String(e) + "\"";
  if (estado == CONECTADO) {
    j += ",\"ssid\":\"" + jsonEscape(WiFi.SSID()) + "\"";
    j += ",\"ip\":\"" + WiFi.localIP().toString() + "\"";
    j += ",\"host\":\"" + String(hostname) + ".local\"";
    // A página já recebeu o novo endereço: agora o AP pode ser desligado.
    if (apAtivo && !statusEntregue) {
      statusEntregue = true;
      tempoEntrega = millis();
    }
  }
  j += ",\"apAtivo\":" + String(apAtivo ? "true" : "false") + "}";
  server.send(200, "application/json", j);
}

void handleEsquecer() {
  limparCredenciais();
  server.send(200, "text/plain", "ok");
  reiniciarEm = millis() + 1000;
}

void handleMedidaIniciar() {
  if (!server.hasArg("idEnsaio") || !server.hasArg("apiBase")) {
    server.send(400, "text/plain", "Parametros idEnsaio e apiBase obrigatorios");
    return;
  }

  id_ensaio_medidas = strtoull(server.arg("idEnsaio").c_str(), nullptr, 10);
  api_base_medidas = server.arg("apiBase");
  if (!api_base_medidas.endsWith("/")) api_base_medidas += "/";
  envio_medidas_ativo = id_ensaio_medidas > 0;
  tempo_ultima_medida_s = 0;
  server.send(200, "application/json", "{\"success\":true}");
}

void handleTemperatura() {
  String j = "{\"temperatura\":" + String(temperatura_ultima_medida, 2);
  j += ",\"tempo\":" + String(tempo_ultima_medida_s);
  j += ",\"ativo\":" + String(processo_ativo ? "true" : "false");
  j += ",\"idReceita\":" + String((unsigned long)id_receita_ativa);
  j += ",\"idEnsaio\":" + String((unsigned long)id_ensaio_medidas) + "}";
  server.send(200, "application/json", j);
}

// ---------------------------------------------------------------------
// POST /receita (idReceita, idEnsaio, apiBase, pontos)
//   pontos = "tempo_s,temperatura;tempo_s,temperatura;..."  (o 1o ponto e o P0, em t = 0)
// Valida, entrega a receita para a tarefa de controle e inicia o processo.
// ---------------------------------------------------------------------
#define RECEITA_MAX_PONTOS   100
#define TEMP_LIMITE_RECEITA  650.0   // manter igual a MAX_TEMP do app.js

static bool erroReceita(const char* msg) {
  server.send(400, "text/plain", msg);
  return false;
}

void handleReceita() {
  if (!server.hasArg("pontos") || !server.hasArg("idReceita") ||
      !server.hasArg("idEnsaio") || !server.hasArg("apiBase")) {
    erroReceita("Parametros pontos, idReceita, idEnsaio e apiBase obrigatorios");
    return;
  }

  unsigned long long idReceita = strtoull(server.arg("idReceita").c_str(), nullptr, 10);
  unsigned long long idEnsaio  = strtoull(server.arg("idEnsaio").c_str(), nullptr, 10);
  if (idReceita == 0 || idEnsaio == 0) {
    erroReceita("idReceita e idEnsaio invalidos");
    return;
  }

  String apiBase = server.arg("apiBase");
  if (apiBase.length() == 0 || apiBase.indexOf("localhost") >= 0 || apiBase.indexOf("127.0.0.1") >= 0) {
    erroReceita("apiBase invalido: use o IP do PC, nao localhost");
    return;
  }
  if (!apiBase.endsWith("/")) apiBase += "/";

  // Interpreta "t,T;t,T;..."
  std::vector<Ponto> nova;
  const String pontos = server.arg("pontos");
  int ini = 0;
  while (ini < (int)pontos.length()) {
    int fim = pontos.indexOf(';', ini);
    if (fim < 0) fim = pontos.length();
    String item = pontos.substring(ini, fim);
    int sep = item.indexOf(',');
    if (sep <= 0 || sep >= (int)item.length() - 1) {
      erroReceita("Formato de ponto invalido");
      return;
    }
    Ponto p;
    p.tempo = item.substring(0, sep).toDouble();
    p.temperatura = item.substring(sep + 1).toDouble();
    nova.push_back(p);
    if (nova.size() > RECEITA_MAX_PONTOS) {
      erroReceita("Pontos demais na receita");
      return;
    }
    ini = fim + 1;
  }

  // Validações de segurança
  if (nova.size() < 2) { erroReceita("Receita precisa de pelo menos 2 pontos"); return; }
  if (nova[0].tempo != 0) { erroReceita("O primeiro ponto deve estar em t = 0"); return; }
  for (size_t i = 0; i < nova.size(); i++) {
    if (nova[i].temperatura < 0 || nova[i].temperatura > TEMP_LIMITE_RECEITA) {
      erroReceita("Temperatura fora do limite permitido");
      return;
    }
    if (i > 0 && nova[i].tempo <= nova[i - 1].tempo) {
      erroReceita("Os tempos devem ser estritamente crescentes");
      return;
    }
  }

  size_t n = nova.size();
  agendarReceita(nova, idReceita, idEnsaio, apiBase);
  Serial.printf("Receita recebida: idReceita=%llu idEnsaio=%llu pontos=%u\n",
                idReceita, idEnsaio, (unsigned)n);
  server.send(200, "application/json", "{\"success\":true,\"pontos\":" + String((unsigned)n) + "}");
}

// POST /parar -> desliga o forno
void handleParar() {
  pararProcesso();
  Serial.println("Processo interrompido pela interface.");
  server.send(200, "application/json", "{\"success\":true}");
}