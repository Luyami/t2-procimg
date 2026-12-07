#include "lu_codec.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <cerrno>
#include <cstdio>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <direct.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
namespace {
using Byte = std::uint8_t;
using Bytes = std::vector<Byte>;
using U32 = std::uint32_t;
using U64 = std::uint64_t;

void exigir(bool ok, const char* mensagem) {
    if (!ok) throw std::runtime_error(mensagem);
}

Bytes lerArquivo(const std::string& nome) {
    std::ifstream in(nome, std::ios::binary);
    exigir(in.is_open(), "Nao foi possivel abrir o arquivo de entrada");
    Bytes dados{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    exigir(!in.bad(), "Erro de leitura");
    return dados;
}

void salvar(const std::string& saida, const Bytes& dados) {
    std::string pasta;
    for (unsigned i = 0; ; ++i) {
        std::ostringstream nome;
        nome << saida << ".tmp-" << i;
        pasta = nome.str();
#ifdef _WIN32
        if (_mkdir(pasta.c_str()) == 0) break;
#else
        if (mkdir(pasta.c_str(), 0700) == 0) break;
#endif
        exigir(errno == EEXIST, "Erro ao criar pasta temporaria");
    }
    const std::string temporario = pasta + "/dados";
    auto limpar = [&] {
        std::remove(temporario.c_str());
#ifdef _WIN32
        _rmdir(pasta.c_str());
#else
        rmdir(pasta.c_str());
#endif
    };
    try {
        std::ofstream out(temporario.c_str(), std::ios::binary);
        out.write(reinterpret_cast<const char*>(dados.data()),
                  static_cast<std::streamsize>(dados.size()));
        out.close();
        exigir(bool(out), "Erro ao gravar arquivo de saida");
#ifdef _WIN32
        exigir(MoveFileExA(temporario.c_str(), saida.c_str(), MOVEFILE_REPLACE_EXISTING) != 0,
               "Erro ao publicar arquivo de saida");
#else
        exigir(std::rename(temporario.c_str(), saida.c_str()) == 0, "Erro ao publicar arquivo de saida");
#endif
    } catch (...) {
        limpar();
        throw;
    }
    limpar();
}

U64 lerLE(const Bytes& b, size_t pos, unsigned n) {
    exigir(pos <= b.size() && n <= b.size() - pos, "Cabecalho truncado");
    U64 v = 0;
    for (unsigned i = 0; i < n; ++i) v |= U64(b[pos + i]) << (8 * i);
    return v;
}

void anexarLE(Bytes& b, U64 valor, unsigned n) {
    for (unsigned i = 0; i < n; ++i) b.push_back(Byte(valor >> (8 * i)));
}

struct Bits {
    Bytes bytes;
    U64 tamanho = 0;
    void escrever(U64 valor, unsigned n) {
        for (unsigned i = n; i > 0; --i) {
            if (tamanho % 8 == 0) bytes.push_back(0);
            bytes.back() |= Byte(((valor >> (i - 1)) & 1) << (7 - tamanho % 8));
            ++tamanho;
        }
    }
};

struct Leitor {
    const Bytes& bytes;
    U64 pos, fim;
    U64 ler(unsigned n) {
        exigir(n <= fim - pos, "Fluxo de bits truncado");
        U64 v = 0;
        while (n--) {
            v = (v << 1) | ((bytes[size_t(pos / 8)] >> (7 - pos % 8)) & 1);
            ++pos;
        }
        return v;
    }
    void terminar(bool permitePadding) {
        U64 resto = fim - pos;
        exigir(resto == 0 || (permitePadding && resto < 8 && ler(unsigned(resto)) == 0),
               "Bits excedentes ou padding invalido");
    }
};

unsigned largura(U64 valor) {
    unsigned n = 1;
    while (valor >>= 1) ++n;
    return n;
}

struct Planos {
    U32 w, h;
    std::array<Bytes, 4> rgb;
};

U64 numPixels(U32 w, U32 h) {
    U64 n = U64(w) * h;
    exigir(w && h && w <= INT32_MAX && h <= INT32_MAX && n <= UINT32_MAX &&
           n <= std::numeric_limits<size_t>::max(), "Dimensoes fora da faixa");
    return n;
}

U64 passoBMP(U32 w) { return (U64(w) * 3 + 3) & ~U64(3); }

struct PlanoReduzido {
    unsigned largura;
    Bits amostras;
};

PlanoReduzido reduzirBits(const Bytes& plano) {
    PlanoReduzido r{largura(*std::max_element(plano.begin(), plano.end())), {}};
    for (Byte valor : plano) r.amostras.escrever(valor, r.largura);
    return r;
}

// Cada sequencia usa Exp-Golomb(comprimento - 1) seguido de uma amostra.
Bits aplicarRLE(const PlanoReduzido& plano) {
    Leitor in{plano.amostras.bytes, 0, plano.amostras.tamanho};
    Bits out;
    U64 anterior = in.ler(plano.largura), repeticoes = 1;
    auto emitir = [&] {
        unsigned n = largura(repeticoes);
        out.escrever(0, n - 1);
        out.escrever(repeticoes, n);
        out.escrever(anterior, plano.largura);
    };
    while (in.pos < in.fim) {
        U64 valor = in.ler(plano.largura);
        if (valor == anterior) { ++repeticoes; continue; }
        emitir();
        anterior = valor;
        repeticoes = 1;
    }
    emitir();
    return out;
}

U64 lerContagem(Leitor& in) {
    unsigned zeros = 0;
    while (!in.ler(1)) exigir(++zeros < 32, "Comprimento RLE invalido");
    return (U64(1) << zeros) | in.ler(zeros);
}

// Junta todas as contagens em um fluxo. Depois de alinha-lo a um byte,
// escreve os deltas entre os valores das sequencias, modulo 2^bits.
Bits separarContagensEDeltas(const Bits& rle, unsigned bits) {
    Leitor pares{rle.bytes, 0, rle.tamanho};
    Bits contagens, deltas;
    U64 anterior = 0;
    while (pares.pos < pares.fim) {
        U64 n = lerContagem(pares);
        unsigned k = largura(n);
        contagens.escrever(0, k - 1);
        contagens.escrever(n, k);
        U64 valor = pares.ler(bits);
        deltas.escrever(valor - anterior, bits);
        anterior = valor;
    }
    contagens.tamanho = U64(contagens.bytes.size()) * 8;
    contagens.bytes.insert(contagens.bytes.end(), deltas.bytes.begin(), deltas.bytes.end());
    contagens.tamanho += deltas.tamanho;
    return contagens;
}

Bytes desfazerRLE(Leitor& in, unsigned bits, size_t pixels, bool separados) {
    Leitor contagens = in;
    if (separados) {
        size_t restantes = pixels;
        while (restantes) {
            U64 n = lerContagem(in);
            exigir(n <= restantes, "Contagem RLE excede o plano");
            restantes -= size_t(n);
        }
        unsigned padding = unsigned((8 - (in.pos - contagens.pos) % 8) % 8);
        exigir(in.ler(padding) == 0, "Padding das contagens invalido");
    }
    Bytes out;
    unsigned anterior = 0;
    while (out.size() < pixels) {
        U64 n = lerContagem(separados ? contagens : in);
        exigir(n <= pixels - out.size(), "Sequencia RLE ultrapassa o plano");
        unsigned valor = unsigned(in.ler(bits));
        if (separados) valor = (anterior + valor) & ((1u << bits) - 1);
        out.insert(out.end(), size_t(n), Byte(valor));
        anterior = valor;
    }
    return out;
}

// As duas etapas seguintes operam sobre os bytes da etapa anterior. O ultimo
// byte de um fluxo RLE parcial e completado com zeros somente para esse fim.
void escreverTamanho(Bits& out, U64 n) {
    while (n >= 128) {
        out.escrever((n & 127) | 128, 8);
        n >>= 7;
    }
    out.escrever(n, 8);
}

size_t lerTamanho(Leitor& in, U64 limite) {
    U64 n = 0;
    for (unsigned shift = 0; shift < 63; shift += 7) {
        U64 b = in.ler(8);
        n |= (b & 127) << shift;
        exigir(n <= limite, "Tamanho descompactado excede o limite do plano");
        if (b < 128) {
            exigir(n > 0 && n <= std::numeric_limits<size_t>::max(), "Tamanho invalido");
            return size_t(n);
        }
    }
    throw std::runtime_error("Tamanho codificado invalido");
}

// LZSS: grupos de ate oito itens. Um bit de controle distingue um literal de
// uma copia (distancia - 1 em 12 bits, comprimento - 3 em 4 bits).
Bits aplicarLZSS(const Bits& entrada) {
    const Bytes& dados = entrada.bytes;
    constexpr size_t janela = 4096, ausente = std::numeric_limits<size_t>::max();
    std::vector<size_t> cabeca(janela, ausente), anterior(janela, ausente);
    auto chave = [&](size_t i) {
        return ((dados[i] * 251u + dados[i+1]) * 251u + dados[i+2]) % janela;
    };
    Bits out;
    escreverTamanho(out, dados.size());
    size_t pos = 0;
    while (pos < dados.size()) {
        size_t controle = out.bytes.size();
        out.bytes.push_back(0);
        for (unsigned item = 0; item < 8 && pos < dados.size(); ++item) {
            size_t maximo = std::min<size_t>(18, dados.size() - pos);
            size_t melhor = 0, distancia = 0;
            if (maximo >= 3) {
                size_t ref = cabeca[chave(pos)];
                for (unsigned tentativa = 0; tentativa < 32 && ref != ausente &&
                     pos - ref <= janela; ++tentativa) {
                    size_t n = 0;
                    while (n < maximo && dados[ref+n] == dados[pos+n]) ++n;
                    if (n > melhor) { melhor = n; distancia = pos - ref; }
                    if (melhor == maximo) break;
                    ref = anterior[ref % janela];
                }
            }
            size_t consumidos = 1;
            if (melhor >= 3) {
                consumidos = melhor;
                out.bytes[controle] |= Byte(1u << (7 - item));
                unsigned par = unsigned((distancia - 1) * 16 + melhor - 3);
                out.bytes.push_back(Byte(par >> 8));
                out.bytes.push_back(Byte(par));
            } else {
                out.bytes.push_back(dados[pos]);
            }
            for (size_t i = pos; i < pos + consumidos && dados.size() - i >= 3; ++i) {
                size_t h = chave(i);
                anterior[i % janela] = cabeca[h];
                cabeca[h] = i;
            }
            pos += consumidos;
        }
    }
    out.tamanho = U64(out.bytes.size()) * 8;
    return out;
}

Bytes desfazerLZSS(Leitor& in, U64 limite) {
    size_t tamanho = lerTamanho(in, limite);
    Bytes out;
    while (out.size() < tamanho) {
        unsigned flags = unsigned(in.ler(8));
        for (unsigned i = 0; i < 8 && out.size() < tamanho; ++i) {
            if (!(flags & (128u >> i))) {
                out.push_back(Byte(in.ler(8)));
                continue;
            }
            unsigned par = unsigned(in.ler(16));
            size_t distancia = (par >> 4) + 1, n = (par & 15) + 3;
            exigir(distancia <= out.size() && n <= tamanho - out.size(), "Copia LZSS invalida");
            while (n--) {
                Byte valor = out[out.size() - distancia];
                out.push_back(valor);
            }
        }
    }
    return out;
}

struct No {
    int valor, esq, dir;
    U64 frequencia;
    No(int v = -1, int e = -1, int d = -1, U64 f = 0)
        : valor(v), esq(e), dir(d), frequencia(f) {}
};

void gravarArvore(const std::vector<No>& nos, int id, Bits& out, Bytes& caminho,
                  std::array<Bytes, 256>& codigos) {
    const No& no = nos[id];
    out.escrever(no.valor >= 0, 1);
    if (no.valor >= 0) {
        out.escrever(unsigned(no.valor), 8);
        codigos[no.valor] = caminho;
        return;
    }
    caminho.push_back(0);
    gravarArvore(nos, no.esq, out, caminho, codigos);
    caminho.back() = 1;
    gravarArvore(nos, no.dir, out, caminho, codigos);
    caminho.pop_back();
}

Bits aplicarHuffman(const Bits& entrada) {
    std::array<U64, 256> freq{};
    for (Byte b : entrada.bytes) ++freq[b];
    std::vector<No> nos;
    auto ordem = [&](int a, int b) {
        if (nos[a].frequencia == nos[b].frequencia) return a > b;
        return nos[a].frequencia > nos[b].frequencia;
    };
    std::priority_queue<int, std::vector<int>, decltype(ordem)> fila(ordem);
    for (int b = 0; b < 256; ++b) {
        if (!freq[b]) continue;
        nos.push_back({b, -1, -1, freq[b]});
        fila.push(int(nos.size()) - 1);
    }
    while (fila.size() > 1) {
        int a = fila.top(); fila.pop();
        int b = fila.top(); fila.pop();
        nos.push_back({-1, a, b, nos[a].frequencia + nos[b].frequencia});
        fila.push(int(nos.size()) - 1);
    }
    Bits out;
    escreverTamanho(out, entrada.bytes.size());
    std::array<Bytes, 256> codigos;
    Bytes caminho;
    gravarArvore(nos, fila.top(), out, caminho, codigos);
    for (Byte b : entrada.bytes)
        for (Byte bit : codigos[b]) out.escrever(bit, 1);
    return out;
}

int lerArvore(Leitor& in, std::vector<No>& nos, unsigned nivel, std::array<bool,256>& vistos) {
    exigir(nivel <= 255 && nos.size() < 511, "Arvore de Huffman invalida");
    int id = int(nos.size());
    nos.emplace_back();
    if (in.ler(1)) {
        Byte valor = Byte(in.ler(8));
        exigir(!vistos[valor], "Simbolo Huffman duplicado");
        vistos[valor] = true;
        nos[id].valor = valor;
    } else {
        int esq = lerArvore(in, nos, nivel + 1, vistos);
        int dir = lerArvore(in, nos, nivel + 1, vistos);
        nos[id].esq = esq;
        nos[id].dir = dir;
    }
    return id;
}

Bytes desfazerHuffman(Leitor& in, U64 limite) {
    size_t tamanho = lerTamanho(in, limite);
    std::vector<No> nos;
    std::array<bool,256> vistos{};
    lerArvore(in, nos, 0, vistos);
    if (nos[0].valor >= 0) return Bytes(tamanho, Byte(nos[0].valor));
    Bytes out;
    while (out.size() < tamanho) {
        int id = 0;
        while (nos[id].valor < 0) id = in.ler(1) ? nos[id].dir : nos[id].esq;
        out.push_back(Byte(nos[id].valor));
    }
    return out;
}

// CRLE v3: codificador de intervalo binario, com probabilidades em 12 bits.
// Encoder e decoder atualizam cada probabilidade depois de consumir o bit.
using Prob = std::uint16_t;
void adaptar(Prob& p, bool um) {
    if (um) p -= p >> 5;
    else p += (4096 - p) >> 5;
}

struct CodIntervalo {
    Bytes dados;
    U64 baixo = 0;
    U32 faixa = UINT32_MAX;
    Byte cache = 0;
    size_t pendentes = 1;
    void emitirByte() {
        U32 lo = U32(baixo);
        unsigned carry = unsigned(baixo >> 32);
        if (lo < 0xff000000u || carry) {
            Byte v = cache;
            do { dados.push_back(Byte(v + carry)); v = 255; } while (--pendentes);
            cache = Byte(lo >> 24);
        }
        ++pendentes;
        baixo = U32(lo << 8);
    }
    void bit(Prob& p, bool um) {
        U32 divisor = (faixa >> 12) * p;
        if (um) { baixo += divisor; faixa -= divisor; }
        else faixa = divisor;
        adaptar(p, um);
        if (faixa < (1u << 24)) { faixa <<= 8; emitirByte(); }
    }
    void terminar() { for (unsigned i = 0; i < 5; ++i) emitirByte(); }
};

struct DecIntervalo {
    Leitor& in;
    U32 codigo = 0, faixa = UINT32_MAX;
    explicit DecIntervalo(Leitor& leitor) : in(leitor) {
        exigir(in.ler(8) == 0, "Inicio de intervalo invalido");
        codigo = U32(in.ler(32));
    }
    bool bit(Prob& p) {
        U32 divisor = (faixa >> 12) * p;
        bool um = codigo >= divisor;
        if (um) { codigo -= divisor; faixa -= divisor; }
        else faixa = divisor;
        adaptar(p, um);
        if (faixa < (1u << 24)) {
            faixa <<= 8;
            codigo = (codigo << 8) | U32(in.ler(8));
        }
        return um;
    }
};

int limitar(int v, int a, int b) { return std::max(a, std::min(v, b)); }

struct Amostras {
    Bytes valores, paleta;
    unsigned bits;
};

Amostras indexarPaleta(const Bytes& plano) {
    std::array<bool,256> presente{};
    for (Byte v : plano) presente[v] = true;
    Amostras a;
    std::array<Byte,256> indice{};
    for (unsigned v = 0; v < 256; ++v) {
        if (presente[v]) {
            indice[v] = Byte(a.paleta.size());
            a.paleta.push_back(Byte(v));
        }
    }
    a.bits = largura(a.paleta.size() - 1);
    if (a.paleta.size() < 256) {
        a.valores.reserve(plano.size());
        for (Byte v : plano) a.valores.push_back(indice[v]);
    }
    return a;
}

// Os gradientes quantizados identificam bordas parecidas. Gradientes de
// sinais opostos compartilham estatisticas invertendo o sinal do residuo.
int classeGradiente(int d) {
    int a = std::abs(d);
    int classe = (a > 0) + (a > 2) + (a > 7) + (a > 20);
    return d < 0 ? -classe : classe;
}

struct Estatistica {
    int soma = 0, n = 4;
    std::array<int,4> erro{{32,32,32,32}};
};

struct Previsao {
    std::array<int,4> candidatos;
    int classe, sinal, contexto, base, valor;
    std::array<int,6> gradientes;
};

struct Preditor {
    int modo, mascara, ultimoErro = 0;
    std::array<Estatistica,365> historico;
    // Filtro linear adaptativo. Pesos em ponto fixo para reconstruir
    // exatamente a mesma previsao em qualquer compilador.
    std::array<std::array<int,6>,11> pesosFiltro{};
    Preditor(int m, unsigned bits) : modo(m), mascara((1 << bits) - 1) {}

    Previsao prever(const Bytes& plano, size_t pos, size_t x, size_t w) const {
        int esq = x ? plano[pos-1] : (pos >= w ? plano[pos-w] : 0);
        int cima = pos >= w ? plano[pos-w] : esq;
        int diag = pos >= w && x ? plano[pos-w-1] : cima;
        int dir = pos >= w && x+1 < w ? plano[pos-w+1] : cima;
        int d1 = dir-cima, d2 = cima-diag, d3 = diag-esq;
        int classe = 81*classeGradiente(d1) + 9*classeGradiente(d2) + classeGradiente(d3);
        int sinal = classe < 0 ? -1 : 1;
        classe *= sinal;
        int atividade = std::abs(d1) + std::abs(d2) + std::abs(d3);
        int contexto = (atividade ? int(largura(atividade)) : 0) * 4 +
                       std::min(3, (ultimoErro ? int(largura(ultimoErro)) : 0) / 2);
        int grad = limitar(esq + cima - diag, 0, mascara);
        int med = limitar(grad, std::min(esq,cima), std::max(esq,cima));
        std::array<int,4> candidatos{{med, grad, esq, cima}};
        const Estatistica& est = historico[classe];
        int base = modo == 1 ? grad : med;
        if (modo == 2) {
            int soma = 0, pesos = 0;
            for (size_t i = 0; i < candidatos.size(); ++i) {
                int peso = 16384 / (8 + est.erro[i]);
                soma += peso * candidatos[i];
                pesos += peso;
            }
            base = (soma + pesos/2) / pesos;
        }
        Previsao p{candidatos, classe, sinal, contexto, base, 0, {}};
        if (modo == 3) {
            int esq2 = x >= 2 ? plano[pos-2] : esq;
            int cima2 = pos / w >= 2 ? plano[pos-w-w] : cima;
            p.gradientes = {{esq-cima, cima-diag, dir-cima, esq-esq2, cima-cima2, grad-med}};
            const auto& pesos = pesosFiltro[contexto/4];
            int correcao = 0;
            for (size_t j = 0; j < pesos.size(); ++j) correcao += pesos[j] * p.gradientes[j];
            p.base = limitar(med + correcao / 1024, 0, mascara);
        }
        p.valor = limitar(p.base + sinal * (est.soma / est.n), 0, mascara);
        return p;
    }

    void observar(const Previsao& p, int real) {
        auto& est = historico[p.classe];
        est.soma += p.sinal * (real - p.base);
        if (++est.n == 64) { est.n /= 2; est.soma /= 2; }
        if (modo == 2)
            for (size_t i = 0; i < est.erro.size(); ++i)
                est.erro[i] += std::abs(real - p.candidatos[i]) - (est.erro[i] >> 4);
        if (modo == 3) {
            auto& pesos = pesosFiltro[p.contexto/4];
            int energia = 32;
            for (int g : p.gradientes) energia += g*g;
            for (size_t j = 0; j < pesos.size(); ++j) {
                int passo = 96 * (real-p.valor) * p.gradientes[j] / energia;
                pesos[j] = limitar(pesos[j] + passo, -2048, 2048);
            }
        }
        ultimoErro = std::abs(real - p.valor);
    }
};

struct Residuos { Bytes valores, contextos; };

Residuos preverPlano(const Bytes& plano, size_t w, unsigned bits, int modo) {
    Preditor modelo(modo, bits);
    Residuos r;
    r.valores.resize(plano.size());
    r.contextos.resize(plano.size());
    size_t x = 0;
    for (size_t i = 0; i < plano.size(); ++i) {
        auto p = modelo.prever(plano, i, x, w);
        int d = int(unsigned(p.sinal * (plano[i] - p.valor)) & unsigned(modelo.mascara));
        if (d > modelo.mascara/2) d -= modelo.mascara + 1;
        r.valores[i] = Byte(d < 0 ? -2*d-1 : 2*d);
        r.contextos[i] = Byte(p.contexto);
        modelo.observar(p, plano[i]);
        if (++x == w) x = 0;
    }
    return r;
}

// Um modelo por nivel de atividade local e erro anterior. Os bits mais
// significativos do residuo sao codificados primeiro numa arvore binaria.
struct ModelosIntervalo {
    std::array<std::array<Prob,256>,44> simbolos;
    std::array<std::array<Prob,64>,44> runs;
    ModelosIntervalo() {
        for (auto& linha : simbolos) linha.fill(2048);
        for (auto& linha : runs) linha.fill(2048);
    }
};

Bits codificarResiduos(const Residuos& r, unsigned bits, int modo, const Bytes& paleta) {
    ModelosIntervalo m;
    CodIntervalo out;
    out.dados.push_back(Byte(modo | (paleta.empty() ? 0 : 4)));
    if (!paleta.empty()) {
        out.dados.push_back(Byte(paleta.size()-1));
        out.dados.insert(out.dados.end(), paleta.begin(), paleta.end());
    }
    for (size_t i = 0; i < r.valores.size();) {
        Byte v = r.valores[i], ctx = r.contextos[i];
        unsigned no = 1;
        for (unsigned j = bits; j > 0; --j) {
            unsigned b = (v >> (j-1)) & 1;
            out.bit(m.simbolos[ctx][no], b != 0);
            no = 2*no + b;
        }
        ++i;
        if (v == 0) {
            size_t inicio = i-1;
            while (i < r.valores.size() && r.valores[i] == 0) ++i;
            U64 n = i-inicio;
            unsigned k = largura(n)-1;
            auto& probs = m.runs[ctx];
            for (unsigned j = 0; j < k; ++j) out.bit(probs[j], false);
            out.bit(probs[k], true);
            for (unsigned j = k; j > 0; --j) out.bit(probs[32+j-1], ((n >> (j-1)) & 1) != 0);
        }
    }
    out.terminar();
    Bits fluxo;
    fluxo.bytes.swap(out.dados);
    fluxo.tamanho = U64(fluxo.bytes.size()) * 8;
    return fluxo;
}

Bytes reconstruirPrevisoes(Leitor& in, size_t w, size_t pixels, unsigned bits) {
    unsigned op = unsigned(in.ler(8));
    exigir(op < 8, "Preditor desconhecido");
    Bytes paleta;
    if (op & 4) {
        unsigned n = 1 + unsigned(in.ler(8));
        exigir(n <= (1u << bits), "Tamanho de paleta invalido");
        for (unsigned i = 0; i < n; ++i) {
            unsigned v = unsigned(in.ler(8));
            exigir(v < (1u << bits) && (!i || v > paleta.back()), "Paleta invalida");
            paleta.push_back(Byte(v));
        }
        bits = largura(n-1);
    }
    DecIntervalo dec(in);
    ModelosIntervalo m;
    Preditor modelo(op & 3, bits);
    Bytes plano;
    size_t zeros = 0, x = 0;
    for (size_t i = 0; i < pixels; ++i) {
        auto p = modelo.prever(plano, i, x, w);
        unsigned simbolo = 0;
        if (zeros) --zeros;
        else {
            unsigned no = 1;
            for (unsigned j = 0; j < bits; ++j)
                no = 2*no + dec.bit(m.simbolos[p.contexto][no]);
            simbolo = no - (1u << bits);
            if (!simbolo) {
                unsigned k = 0;
                auto& probs = m.runs[p.contexto];
                while (!dec.bit(probs[k])) exigir(++k < 32, "Run preditivo invalido");
                U64 n = 1;
                while (k) n = 2*n + dec.bit(probs[32 + --k]);
                exigir(n <= pixels-i, "Run preditivo excede o plano");
                zeros = size_t(n-1);
            }
        }
        int d = simbolo & 1 ? -int((simbolo+1)/2) : int(simbolo/2);
        int real = int(unsigned(p.valor + p.sinal*d) & unsigned(modelo.mascara));
        exigir(paleta.empty() || size_t(real) < paleta.size(), "Indice de paleta invalido");
        plano.push_back(Byte(real));
        modelo.observar(p, real);
        if (++x == w) x = 0;
    }
    if (!paleta.empty()) for (auto& v : plano) v = paleta[v];
    return plano;
}

constexpr Byte LZSS = 1, HUFFMAN = 2, DELTAS = 4, LITERAL = 8, PREDITIVO = 9;
struct Canal {
    unsigned bits;
    Byte etapas;
    Bits dados;
};

// CRLE v2/v3: cabecalho de 43 bytes (inteiros little-endian).
// "CRLE", versao u32, largura u32, altura u32, 3 x [descritor u8, offset u64].
// No descritor: bits 0..3 = largura, 4 = LZSS, 5 = Huffman, 6 = contagens/deltas.
// Na v3, nibble superior 8 = valores literais, 9 = preditor/RLE/intervalo.
// Offsets em bits desde R. So ha padding no fim do arquivo, nunca entre canais.
Bytes montarCRLE(const Planos& p, const std::vector<Canal>& canais) {
    Bits out;
    out.bytes = {'C','R','L','E'};
    bool usaV3 = std::any_of(canais.begin(), canais.end(),
        [](const Canal& canal) { return canal.etapas >= LITERAL; });
    anexarLE(out.bytes, canais.size() == 4 ? 4 : (usaV3 ? 3 : 2), 4);
    anexarLE(out.bytes, p.w, 4);
    anexarLE(out.bytes, p.h, 4);
    U64 offset = 0;
    for (const auto& canal : canais) {
        out.bytes.push_back(Byte(canal.bits | (canal.etapas << 4)));
        anexarLE(out.bytes, offset, 8);
        offset += canal.dados.tamanho;
    }
    out.tamanho = U64(out.bytes.size()) * 8;
    for (const auto& canal : canais) {
        Leitor in{canal.dados.bytes, 0, canal.dados.tamanho};
        while (in.pos < in.fim) {
            unsigned n = unsigned(std::min<U64>(8, in.fim - in.pos));
            out.escrever(in.ler(n), n);
        }
    }
    return std::move(out.bytes);
}

Bytes lerRLEouLZSS(Leitor& fluxo, unsigned etapas, unsigned bits, size_t pixels,
                    U64 limiteRLE, bool permitePadding) {
    if (etapas & LZSS) {
        Bytes rle = desfazerLZSS(fluxo, limiteRLE);
        fluxo.terminar(permitePadding);
        Leitor leitor{rle, 0, U64(rle.size()) * 8};
        Bytes plano = desfazerRLE(leitor, bits, pixels, etapas & DELTAS);
        leitor.terminar(true);
        return plano;
    }
    Bytes plano = desfazerRLE(fluxo, bits, pixels, etapas & DELTAS);
    fluxo.terminar(permitePadding);
    return plano;
}

Planos lerCRLE(const Bytes& arquivo, int maxSide) {
    // v4 acrescenta um descritor para o alfa e usa o mesmo codec nos quatro planos.
    exigir(arquivo.size() >= 43 && std::equal(arquivo.begin(), arquivo.begin()+4, "CRLE"),
           "Cabecalho CRLE invalido");
    U64 versao = lerLE(arquivo, 4, 4);
    exigir(versao >= 1 && versao <= 4, "Versao CRLE desconhecida");
    Planos p{U32(lerLE(arquivo, 8, 4)), U32(lerLE(arquivo, 12, 4)), {}};
    exigir(p.w <= unsigned(maxSide) && p.h <= unsigned(maxSide), "Image exceeds maximum texture size");
    size_t pixels = size_t(numPixels(p.w, p.h));
    exigir(pixels <= Bytes().max_size()/4, "Image is too large");
    exigir(54 + passoBMP(p.w) * p.h <= UINT32_MAX, "Dimensoes excedem o tamanho do BMP");
    const size_t canais = versao == 4 ? 4 : 3;
    const size_t header = 16 + 9*canais;
    exigir(arquivo.size() >= header, "Cabecalho truncado");
    const U64 cabecalho = header*8;
    U64 offsets[5]{};
    offsets[canais] = U64(arquivo.size()-header)*8;
    for (size_t c = 0; c < canais; ++c) offsets[c] = lerLE(arquivo, 17+9*c, 8);
    exigir(offsets[0] == 0, "Offset inicial invalido");
    for (size_t c = 0; c < canais; ++c)
        exigir(offsets[c] < offsets[c+1], "Offsets invalidos");
    for (size_t c = 0; c < canais; ++c) {
        Byte descritor = arquivo[16 + 9*c];
        unsigned bits = descritor & 15, etapas = descritor >> 4;
        unsigned maxModo = versao == 1 ? 0 : (versao == 2 ? 7 : PREDITIVO);
        exigir(bits >= 1 && bits <= 8 && etapas <= maxModo,
               "Descritor de canal invalido");
        Leitor fluxo{arquivo, cabecalho + offsets[c], cabecalho + offsets[c+1]};
        if (etapas == LITERAL || etapas == PREDITIVO) {
            if (etapas == PREDITIVO)
                p.rgb[c] = reconstruirPrevisoes(fluxo, p.w, pixels, bits);
            else {
                exigir(U64(pixels)*bits <= fluxo.fim-fluxo.pos, "Plano literal truncado");
                p.rgb[c].resize(pixels);
                for (auto& v : p.rgb[c]) v = Byte(fluxo.ler(bits));
            }
            fluxo.terminar(c+1 == canais);
            continue;
        }
        // O codigo de um comprimento n custa no maximo 2*n bits.
        U64 limiteRLE = (U64(pixels) * (bits + 2) + 7) / 8;
        if (etapas & DELTAS) ++limiteRLE; // alinhamento entre contagens e valores
        bool temLZSS = (etapas & LZSS) != 0;
        if (etapas & HUFFMAN) {
            U64 limite = temLZSS ? limiteRLE + (limiteRLE + 7) / 8 + 9 : limiteRLE;
            Bytes dados = desfazerHuffman(fluxo, limite);
            fluxo.terminar(c+1 == canais);
            Leitor interno{dados, 0, U64(dados.size()) * 8};
            p.rgb[c] = lerRLEouLZSS(interno, etapas, bits, pixels, limiteRLE, !temLZSS);
        } else {
            p.rgb[c] = lerRLEouLZSS(fluxo, etapas, bits, pixels, limiteRLE, c+1 == canais);
        }
    }
    return p;
}
} // namespace

void lu::pack(const std::string& destino, int width, int height, const Bytes& rgba) {
    size_t pixels = size_t(numPixels(width, height));
    exigir(rgba.size()/4 == pixels && rgba.size()%4 == 0, "Invalid RGBA buffer");
    bool alpha = false;
    for (size_t i = 3; i < rgba.size(); i += 4)
        if (rgba[i] != 255) { alpha = true; break; }
    Planos planos{U32(width), U32(height), {}};
    std::vector<Canal> canais(alpha ? 4 : 3);
    for (size_t c = 0; c < canais.size(); ++c) {
        planos.rgb[c].resize(pixels);
        for (size_t i = 0; i < pixels; ++i) planos.rgb[c][i] = rgba[4*i+c];
    }
    exigir(54 + passoBMP(planos.w) * planos.h <= UINT32_MAX, "Dimensoes excedem o tamanho do BMP");
    for (size_t c = 0; c < canais.size(); ++c) {
        auto reduzido = reduzirBits(planos.rgb[c]);
        auto rle = aplicarRLE(reduzido);
        auto deltas = separarContagensEDeltas(rle, reduzido.largura);
        // Testa os mesmos codificadores com pares RLE ou com contagens e deltas.
        for (Byte arranjo : {Byte(0), DELTAS}) {
            Bits& base = arranjo == DELTAS ? deltas : rle;
            auto lzss = aplicarLZSS(base);
            auto huffmanLZSS = aplicarHuffman(lzss);
            auto huffmanBase = aplicarHuffman(base);
            std::array<Bits*,4> opcoes{&base, &lzss, &huffmanBase, &huffmanLZSS};
            auto menor = std::min_element(opcoes.begin(), opcoes.end(),
                [](const Bits* a, const Bits* b) { return a->tamanho < b->tamanho; });
            if (arranjo == 0 || (*menor)->tamanho < canais[c].dados.tamanho)
                canais[c] = {reduzido.largura, Byte(arranjo | (menor - opcoes.begin())),
                             std::move(**menor)};
        }
        if (reduzido.amostras.tamanho < canais[c].dados.tamanho)
            canais[c] = {reduzido.largura, LITERAL, std::move(reduzido.amostras)};

        // Cada candidato usa somente vizinhos do proprio canal. O custo
        // comparado inclui a paleta, o modo e o fechamento do codificador.
        const auto indexado = indexarPaleta(planos.rgb[c]);
        const Bytes semPaleta;
        for (bool usarPaleta : {false, true}) {
            if (usarPaleta && (indexado.paleta.size() == 256 ||
                size_t(indexado.paleta.back()) + 1 == indexado.paleta.size())) continue;
            const auto& amostras = usarPaleta ? indexado.valores : planos.rgb[c];
            unsigned bits = usarPaleta ? indexado.bits : reduzido.largura;
            for (int modo = 0; modo <= 3; ++modo) {
                auto residuos = preverPlano(amostras, planos.w, bits, modo);
                auto fluxo = codificarResiduos(residuos, bits, modo,
                                               usarPaleta ? indexado.paleta : semPaleta);
                if (fluxo.tamanho < canais[c].dados.tamanho)
                    canais[c] = {reduzido.largura, PREDITIVO, std::move(fluxo)};
            }
        }
    }
    salvar(destino, montarCRLE(planos, canais));
}

lu::Image lu::unpack(const std::string& path, int maxSide) {
    Planos p = lerCRLE(lerArquivo(path), maxSide);
    Image img{int(p.w), int(p.h), Bytes(p.rgb[0].size()*4, 255)};
    for (size_t c = 0; c < 4; ++c)
        for (size_t i = 0; i < p.rgb[c].size(); ++i) img.rgba[4*i+c] = p.rgb[c][i];
    return img;
}
