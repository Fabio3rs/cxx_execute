# Resultados locais — 14/10/2026

Máquina: AMD Ryzen 9 5900X 12-Core Processor; Linux-6.14.0-1020-oem-x86_64-with-glibc2.39.

Launcher Release compilado com GCC 13.3. Execução pelo NativeLab MCP, sem builds ou testes concorrentes. Host compartilhado, sem isolamento de CPU. Cada cenário teve três aquecimentos e vinte amostras. Os números são observações deste exemplo, não garantias para outros programas.

- GCC: `g++ (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0`.
- Clang: `clang version 21.0.0git (https://github.com/llvm/llvm-project.git 3bd3e06f3fe418e24af65457877f40cee0544f9d)`.

SHA-256 do launcher: `08f4e9334fb97b683096dcc46097ce03ca489c5a06e60904f8a6bfb3f73341c2`.

## Tempo até o início de main

Tempo medido pelo processo Python desde antes de criar o launcher até receber um marcador emitido no início de `main`. Inclui criação de processo, escalonamento, validação e, quando necessário, compilação. O cenário frio remove somente o cache do launcher, mantendo o page cache do Linux. Fonte: pequeno programa com vector, string e header local, disponível em [benchmark.cpp](benchmark.cpp).

| Cenário | GCC mediana / p95 (ms) | Clang mediana / p95 (ms) |
|---|---:|---:|
| Cache hit | 29.76 / 30.92 | 29.59 / 30.72 |
| Primeira execução completa | 3960.47 / 4200.00 | 4109.63 / 4211.72 |
| Recompilação sem PCH | 567.75 / 581.29 | 688.29 / 698.89 |
| Recompilação com PCH preparada | 615.14 / 635.60 | 825.71 / 847.99 |
| Alteração do script | 627.17 / 647.46 | 819.44 / 835.59 |
| Alteração de header local | 637.93 / 664.55 | 869.40 / 921.06 |

Inicialização mínima (`--version`, incluindo criação do processo): mediana 1.09 ms; p95 1.25 ms.

## Comparação de flags

Cada perfil altera apenas a opção indicada sobre o padrão `-std=c++23 -O0`. `-O2` substitui a otimização efetiva; `-pipe` e `lld` mantêm `-O0`. As compilações são forçadas, preservando a PCH preparada quando aplicável. Valores em ms, mediana / p95.

| Compilador | Perfil | Sem PCH | PCH preparada |
|---|---|---:|---:|
| GCC | base | 567.75 / 581.29 | 615.14 / 635.60 |
| GCC | O2 | 588.68 / 601.50 | 634.28 / 644.13 |
| GCC | pipe | 556.11 / 571.48 | 619.08 / 633.91 |
| GCC | lld | 543.07 / 556.63 | 599.13 / 619.34 |
| Clang | base | 688.29 / 698.89 | 825.71 / 847.99 |
| Clang | O2 | 708.89 / 728.81 | 859.12 / 881.73 |
| Clang | pipe | 677.44 / 695.88 | 826.31 / 845.21 |
| Clang | lld | 670.58 / 689.56 | 813.27 / 840.93 |

## Etapas e tamanhos

Valores do cenário de primeira execução. Compilação e link são medidos juntos. A soma das medianas das etapas não precisa coincidir com a mediana total; a captura de diretórios e outros custos de coordenação também fazem parte do total. Tamanhos são os observados após a última amostra fria.

| Compilador | Gerar PCH (ms) | Compilar + link (ms) | PCH (MiB) | Binário (KiB) | Cache (MiB) |
|---|---:|---:|---:|---:|---:|
| GCC | 3064.71 | 327.01 | 89.98 | 40.09 | 92.04 |
| Clang | 1860.93 | 468.09 | 17.24 | 36.31 | 19.31 |

## Interpretação e reprodução

O cache do executável evita iniciar o compilador e reduz substancialmente o tempo até `main`. A validação conservadora de arquivos e diretórios ainda domina o custo do cache hit. A PCH padrão ampla foi mais lenta que compilar este programa pequeno sem PCH, em ambos os compiladores. Para esse tipo de programa, `--no-pch` é uma opção útil; uma PCH personalizada deve ser avaliada com os headers reais da aplicação. Nenhuma flag deve ser considerada universalmente mais rápida a partir desta amostra.

Os comandos de reprodução estão no [README](../README.md#métricas-testes-e-benchmarks). Dados brutos, etapas, comandos, versões e tamanhos: [baseline](results.json) e [flags](flags-results.json). Cada JSON identifica o executável medido pelo mesmo SHA-256.

## Profilamento do hit do executável — 14/10/2026, 21h BRT

Medições via NativeLab MCP, launcher Release existente, mesmo programa do
benchmark, caches isolados, três aquecimentos e trinta amostras por cenário.
Os tempos abaixo foram medidos sem tracing, com page cache aquecido, sem
isolamento de CPU. “Com PCH” significa que o executável foi originalmente
compilado com PCH: em todos estes hits não há compilação nem carregamento da PCH.

| Executável | Até main mediana / p95 (ms) | Launcher até exec (ms) | Lookup (ms) | Identidade do compilador (ms) |
|---|---:|---:|---:|---:|
| GCC, com PCH | 30,06 / 32,53 | 27,39 | 26,71 | 0,46 |
| GCC, sem PCH | 28,17 / 30,66 | 25,90 | 25,26 | 0,46 |
| Clang, com PCH | 29,50 / 32,97 | 27,07 | 26,45 | 0,41 |
| Clang, sem PCH | 28,00 / 31,48 | 25,64 | 25,00 | 0,42 |

O lookup representa cerca de 97,5% do tempo interno do launcher no caso GCC
com PCH. Seu manifest tem 1.058.855 bytes, 3.750 diretórios e 343 arquivos.
Sem PCH, continuam os mesmos 3.750 diretórios, com 194 arquivos.

O strace desse hit GCC com PCH contabilizou 8.342 chamadas newfstatat,
366 readlink, 144 read, 16 openat e dois flock. newfstatat correspondeu a
90,91% do tempo de syscalls reportado por strace, não do tempo real sem tracing.
Os dois locks levaram aproximadamente 9 microssegundos cada no trace detalhado,
sem evidência de contenção nesta execução sequencial. Não há fsync, rename,
getdents64, criação de subprocesso ou execução de compilador no hit observado.
Os arquivos abertos são bibliotecas do runtime, fonte, dois manifests, locks e
binário. Não há releitura de conteúdo dos headers nem da PCH.

O microbenchmark ligado à biblioteca de produção isolou as operações sobre o
manifest GCC com PCH (30 amostras sem tracing, após três aquecimentos por etapa):

| Operação | Mediana (ms) |
|---|---:|
| Ler e fazer parse do manifest | 0,95 |
| Parse de bytes já em memória | 0,68 |
| Validar manifest completo | 21,54 |
| Validar apenas os diretórios | 19,51 |
| Validar apenas os arquivos | 1,79 |

As etapas isoladas usam cópias e caches aquecidos no mesmo processo: não são uma
decomposição aditiva exata do tempo de uma invocação do launcher. Remover entradas
é apenas uma técnica de diagnóstico, não uma política correta de cache com as
garantias atuais. Callgrind nesse microbenchmark também aponta resolução de
caminhos, fingerprint, alocação de strings e serialização como trabalho relevante
de CPU; suas contagens de instruções não medem tempo de kernel.

O gargalo é a validação dos diretórios de busca em Manifest::valid
(src/dependency.cpp), que faz stat via fingerprint e lstat na resolução de cada
caminho. Isso verifica se apareceram headers que mudariam a resolução dos
includes, mesmo sem alteração dos headers anteriormente utilizados. O tamanho
da árvore de includes instalada influencia o custo até para scripts pequenos.
Não há evidência aqui de que transferir os artefatos do cache para RAM resolveria
o problema: predominam consultas de metadados de dependências externas ao cache.

Existem duas decisões distintas: preservar a invalidação automática e reduzir
consultas duplicadas/serialização, ou mudar o contrato para reutilizar o binário
com base no script/configuração e exigir --rebuild após mudanças externas.
A segunda elimina grande parte deste trabalho, mas deixa de detectar alterações
em headers, bibliotecas e toolchain automaticamente. Nenhuma mudança de política
ou otimização de produção foi aplicada neste profilamento.

Reprodução via NativeLab, a partir da raiz do repositório:

```bash
cxx_execute benchmarks/profile_cache.cpp build/cxx_execute --validate-external --output benchmarks/cache-profile-full
g++ -O3 -std=c++23 -Iinclude benchmarks/profile_manifest.cpp build/libcxx_execute_lib.a -o build/profile_manifest
# Use o caminho do manifest bin-* no cache isolado informado por results.json:
build/profile_manifest /caminho/do/cache/cxx_execute/metadata/bin-CHAVE
valgrind --tool=callgrind --callgrind-out-file=/tmp/manifest.callgrind build/profile_manifest /caminho/do/cache/cxx_execute/metadata/bin-CHAVE
```

Dados: [amostras e manifests](cache-profile/results.json),
[etapas isoladas](cache-profile/manifest-phases.csv),
[resumo strace GCC](cache-profile/g++-pch-strace-summary.txt).
Traces completos comprimidos e perfil Callgrind ficam em cache-profile.
O perf instalado não tem o backend correspondente ao kernel. Callgrind direto
no launcher provoca BYPASS por LD_PRELOAD e não serve para medir esse hit;
por isso o perfil de CPU foi obtido com o microbenchmark das rotinas de produção.

## Padrões novos: hit direto e PCH opcional — 14/10/2026, 21h BRT

Após o diagnóstico, o padrão passou a `validate_external_dependencies = false`
e `pch = false`. A validação externa continua disponível na configuração global
ou adjacente. PCH pode ser ativada com `pch = true`, `--pch-default` ou
`--pch HEADER`. Alterações externas exigem `--rebuild` quando a validação está
desabilitada; recompilações continuam validando a PCH que forem reutilizar.

O caminho direto usa um registro de aproximadamente 600 bytes, contendo apenas
o executável publicado, antes de identificar o compilador. O conteúdo do script,
opções efetivas, cwd e ambiente de compilação entram na chave. Permissões,
symlinks e integridade do próprio binário continuam verificadas. O lookup completo
é usado em misses, com `--rebuild` ou quando a validação externa está habilitada.

Comparação sequencial via NativeLab, mesmo launcher Release, três aquecimentos
e trinta amostras por caso, sem testes/builds concorrentes. Tempos até main incluem
criação de processo e escalonamento. Host sem isolamento de CPU; page cache aquecido.

| Executável | Direto: mediana / p95 (ms) | Validação externa: mediana / p95 (ms) | Launcher direto até exec (ms) |
|---|---:|---:|---:|
| g++-pch | 2.01 / 2.31 | 29.19 / 31.23 | 0.228 |
| g++-no-pch | 2.06 / 2.39 | 28.93 / 32.03 | 0.239 |
| clang++-pch | 2.05 / 2.38 | 31.21 / 32.71 | 0.248 |
| clang++-no-pch | 1.98 / 2.25 | 29.18 / 31.03 | 0.224 |

No GCC sem PCH, o lookup direto levou 0,053 ms (mediana). O strace registrou
26 newfstatat e 213 syscalls no total, contra 8.044 newfstatat no perfil original
sem PCH. O teste de tracing verifica que o hit direto não consulta /usr/include,
metadata/compiler-* ou metadata/bin-*. O perfil “com PCH” usa --pch-default
explicitamente; hits não carregam PCH em nenhum modo.

Validação: build Release, testes unitários e 29 testes de integração reais com
GCC/Clang via NativeLab, sem skips; clang-format e git diff --check passaram.
Os testes cobrem invalidação externa opcional, precedência global/local, hit com
compilador removido, --rebuild, PCH desligada por padrão e overrides via CLI/config,
além de corrupção de artefatos, concorrência e coleta de cache.

Dados brutos: [direto](cache-profile-direct/results.json) e
[validação externa](cache-profile-full/results.json). Ambos registram o mesmo
SHA-256 do launcher e preservam summaries e traces comprimidos.

```bash
cxx_execute benchmarks/profile_cache.cpp build/cxx_execute --output benchmarks/cache-profile-direct
cxx_execute benchmarks/profile_cache.cpp build/cxx_execute --validate-external --output benchmarks/cache-profile-full
```

### Migração do harness para C++

Os números históricos acima foram coletados pelo harness Python original.
Os comandos de reprodução agora usam scripts C++ executados pelo próprio
`cxx_execute`. O novo harness usa `posix_spawnp`, captura diagnósticos em arquivos
privados e mantém o pipe com marcador no início de `main`. Os relatórios novos
identificam esse método no campo `measurement`; a migração não reescreve as
amostras históricas e pode alterar o overhead do processo pai.

# GOAL 1 — correção, otimização e arquitetura — 08/12/2026

Máquina: AMD Ryzen 9 5900X (12C/24T, SHA-NI), 125 GB RAM, btrfs sobre LUKS,
Linux 6.14.0-1020-oem, glibc 2.39. Launchers Release compilados com GCC 14.2.
Compiladores medidos: `g++` (GCC 13.3) e `clang++` 23.1.2. Host compartilhado,
sem isolamento de CPU; por isso as execuções foram **intercaladas** (antes,
depois, antes, depois), 2 rodadas × 10 amostras após 2 aquecimentos, e os
valores abaixo são a média das medianas das rodadas. "Antes" é o commit
b995610; "depois" é o fim do GOAL 1. Dados brutos de uma rodada:
[antes](goal1-before.json), [depois](goal1-after.json).

## Tempo até `main` (ms)

| Cenário | GCC antes | GCC depois | Clang antes | Clang depois |
|---|---:|---:|---:|---:|
| Hit direto (padrão) | 2.01 | 2.04 | 2.00 | 2.05 |
| Hit com validação externa | 26.67 | 7.63 (−71%) | 25.81 | 7.37 (−71%) |
| Descoberta da toolchain (miss) | 626.62 | 328.84 (−48%) | 1784.65 | 398.26 (−78%) |
| Recompilação sem PCH | 346.98 | 279.11 (−20%) | 317.67 | 243.74 (−23%) |
| Construção da PCH | 2730.32 | 2327.74 (−15%) | 1416.06 | 1228.43 (−13%) |
| Primeira execução (fria) | 2993.89 | 2333.72 (−22%) | 2900.95 | 1384.21 (−52%) |

O hit direto foi remedido isoladamente (3 rodadas intercaladas × 40 amostras):
medianas 2.00–2.03 ms antes e depois nos dois compiladores, p95 2.15–2.26 ms;
a diferença da tabela é ruído. Nenhum worker, scanner ou compilador é criado
nesse caminho.

## Etapas (ms, Clang, descoberta)

| Etapa | Antes | Depois |
|---|---:|---:|
| Identidade do compilador | 1472.27 | 155.34 (sondas 52.4, closure 1.2, hash 88.4) |
| Validação + publicação | 96.19 | 22.02 |
| Compilação + link | 212.23 | 215.69 |
| Limpeza do cache | — | 0.33 |

## Decisões medidas

| Decisão | Medição | Resultado |
|---|---|---|
| Hash | picosha2 173 MB/s; SHA-256 portátil 362; SHA-NI 2263; OpenSSL 2278; XXH3-128 23361 | SHA-NI com fallback portátil. XXH3 rejeitado (não resistente a colisões); OpenSSL rejeitado (carregar libcrypto custa no hit direto) |
| stat | 4125 caminhos: stat+lstat 11.35 ms; lstat 5.63; statx igual; fstatat com O_PATH 7.47 | um lstat por caminho com memo de ancestrais |
| Paralelismo da validação | lstat com 1/2/4/8/12/24 threads: 5.63/3.58/1.90/1.05/0.91/0.98 ms; criar+juntar 8 threads 0.18 ms | paralelo acima de 512 registros, blocos de 64 |
| `--jobs` | hit externo 12.9/10.8/8.7/8.5/8.5/8.8 ms e identidade Clang 281/158/156/156/155/155 ms com 1/2/4/8/12/24 | `auto` = min(CPUs, 8) |
| PCH no Clang | `-fpch-validate-input-files-content` na construção e no uso | header tocado sem mudança não força reconstrução |
| Manifest | parse 1.01 → 0.46 ms; validação 21.5 ms (formato 1) → 6.5 ms sequencial / 2.2 ms paralela | formato 2 binário tipado |

PCH e paralelismo não são presumidos vantajosos: a PCH padrão continua mais
lenta que compilar este programa sem PCH, e o hit direto não cria workers.

# GOAL 2 — descoberta de dependências e pacotes — 08/12/2026

Mesma máquina (Ryzen 9 5900X, 24 threads). Launcher Release (GCC 14.2).
Compiladores: `g++-14` (14.2) e `clang++`/`clang-scan-deps` 23.1.2. Cada valor
é a mediana de 15 amostras do tempo de parede de uma invocação completa
(identificação da toolchain a partir do store incluída), com os casos de cada
grupo intercalados após 2 aquecimentos. Reproduzir:
`cxx_execute benchmarks/scan_benchmark.cpp <cxx_execute> 15 out.json`. Dados
brutos: [goal2-results.json](goal2-results.json).

## Uma unidade (ms)

| Varredura | GCC 14 | Clang 23 |
|---|---:|---:|
| Convencional `-M -MG` (unidade com `<iostream>`, `<vector>`, `<map>`, 4 headers locais) | 62.81 | 52.25 |
| P1689 + depfile, mesma unidade | 85.71 | 62.67 |
| P1689 + depfile, interface de módulo | 52.18 | 43.94 |
| Resultado armazenado (hit) | 7.49 | 7.86 |

P1689 custa 37% (GCC, efeito de `-fmodules-ts`) e 20% (Clang) a mais que o
pré-processamento convencional, por isso `auto` só o usa em unidades com
módulos. O hit valida todos os arquivos lidos e os diretórios de busca.

## 16 interfaces de módulo (ms)

| Configuração | `--jobs 1` | `--jobs auto` (8) |
|---|---:|---:|
| GCC 14, um processo por unidade | 754.36 | 115.16 |
| Clang, um processo por unidade | 544.28 | 87.40 |
| Clang, uma compilation database | 269.07 | 86.48 |
| Clang, resultados armazenados | — | 37.91 |

A compilation database compartilha os caches de arquivos e diretivas do
scanner: metade do trabalho sequencial e o mesmo tempo com 8 jobs. Ela é
usada sempre que várias unidades Clang não estão no store; se falhar, cada
unidade é varrida isoladamente. Os resultados são iguais aos das varreduras
isoladas e ainda trazem o caminho do provedor de cada import.

## Pacotes (ms)

| Operação | Mediana |
|---|---:|
| `dpkg-query -S '*/curl/curl.h'` (referência) | 1701.98 |
| `packages find curl/curl.h`, busca direta nas listas (6091 listas, 137 MB) | 58.89 |
| idem, índice SQLite (verificação de frescor 0.014 ms, consulta < 1 ms) | 9.23 |
| idem, resolução armazenada | 2.06 |
| construção do índice a partir de nada (608684 caminhos, 40 MB) | 1297.02 |
| `packages resolve libcurl` (pkg-config) | 7.18 |
| idem, armazenada | 1.96 |
| `scan --resolve` com libxml2 e SDL2 ausentes do caminho padrão | 215.23 |
| idem, com resoluções armazenadas | 75.21 |

O `scan --resolve` armazenado ainda faz duas varreduras: a primeira é parcial
(includes ausentes) e resultados parciais nunca são armazenados; só a segunda,
completa, vem do store. Duas buscas pelo índice levam o tempo de uma consulta
cada. Uma rodada anterior, com 3 amostras, deu os mesmos valores (±3%).

## Decisões medidas

| Decisão | Medição | Resultado |
|---|---|---|
| Índice reverso do dpkg | busca direta 47 ms por header (cache de páginas quente); `dpkg-query -S` 1.1–1.8 s; stat das 6091 listas 15 ms; consulta 0.25 ms | SQLite via `dlopen`, frescor pelo `info/` e pelo `status` do dpkg, atualização incremental, só caminhos sob `include/` |
| Formato do índice | tabela única 117 MB; diretórios e pacotes normalizados 40 MB | normalizado; compactação acima de 25% de páginas livres |
| Concorrência do índice | 6 construções simultâneas | uma escreve, as outras esperam o lock e não reescrevem; `integrity_check` ok, sem duplicatas |
| Lote do Clang | 17 unidades: 1 processo 129 ms (`-j1`) contra 17 processos 415 ms; 57 ms com 8 jobs nos dois | compilation database para unidades Clang não armazenadas |
| Modos de cache da execução | hit `source` 2.15 ms (2.21 antes), `exists` 2.08, `strict` 7.22 (7.26 antes) | `--cache=off|exists|source|strict`, sem regressão no hit padrão |

# GOAL 3 — políticas de build na execução — 09/12/2026

Mesma máquina (Ryzen 9 5900X, 24 threads). Launcher Release (GCC 14.2).
Compiladores: `g++-14` (14.2) e `clang++`/`clang-scan-deps` 23.1.2. Cada valor
é a mediana de 15 amostras do tempo de parede de uma invocação completa (do
spawn ao fim do programa trivial), com os casos de cada grupo intercalados após
dois aquecimentos também intercalados. "Linha de base" é o launcher do commit
anterior ao GOAL 3 (`0ed1213`), compilado igual e intercalado com o atual.
Reproduzir: `cxx_execute benchmarks/build_benchmark.cpp <cxx_execute> 15
out.json [launcher-base]`. Dados brutos: [goal3-results.json](goal3-results.json).

## Hit direto (ms)

| Caso | GCC 14 | Clang 23 |
|---|---:|---:|
| Uma unidade, sem política | 2.20 | 2.23 |
| Uma unidade, linha de base (antes do GOAL 3) | 2.15 | 2.27 |
| Uma unidade, `--dependency-tracking` | 2.22 | 2.09 |
| Uma unidade, `--cache=strict` | 7.60 | 7.37 |
| 8 unidades (`--source`) | 2.49 | 2.45 |
| 8 unidades, store do workspace | 2.34 | 2.26 |
| 7 módulos + importador (`--modules`) | 1.89 | 2.34 |

Sem regressão no caminho padrão: a diferença para a linha de base (±0.05 ms)
está dentro da variação entre amostras. Um hit com políticas custa o mesmo: o
recibo direto é lido antes de qualquer estágio, e nenhum scanner, compilador,
thread ou consulta a pacote é iniciado (verificado por strace na suíte). O
modo `strict` continua em ≈7.5 ms (7.22 no GOAL 2).

## Builds completos (ms, `--rebuild`: sem reuso de objetos; varredura e
toolchain vindos do store)

| Caso | GCC 14 | Clang 23 |
|---|---:|---:|
| Uma unidade, sem política | 300.26 | 285.53 |
| Uma unidade, com rastreamento | 307.19 | 304.63 |
| 8 unidades, `--jobs 1` | 1887.19 | 1469.78 |
| 8 unidades, `--jobs auto` | 361.86 | 312.00 |
| 7 módulos + importador, `--jobs 1` | 271.77 | 354.90 |
| 7 módulos + importador, `--jobs auto` | 143.79 | 199.18 |

O rastreamento com a varredura armazenada custa 7–19 ms (validação do
resultado e plano). O escalonador compila unidades independentes em paralelo:
5.2× (GCC) e 4.7× (Clang) com 8 unidades; com módulos, a cadeia m0 → m1 → m2
limita o ganho a 1.9×.

## Builds incrementais (ms, uma edição nova a cada amostra)

| Edição | GCC 14 | Clang 23 |
|---|---:|---:|
| 1 de 8 unidades | 338.86 | 308.75 |
| Corpo de função numa interface folha | 263.56 | 338.26 |
| Interface na raiz da cadeia (3 interfaces + importador) | 321.07 | 371.57 |

Uma unidade editada recompila só ela e liga os demais objetos do store. Com o
GCC, mudar só o corpo da interface gera a mesma CMI (com `SOURCE_DATE_EPOCH`
fixo) e o importador é reutilizado; o Clang grava o hash do fonte na BMI e
recompila o importador (+75 ms). Antes do `SOURCE_DATE_EPOCH`, o GCC também
recompilava os importadores sempre que a recompilação caía em outro segundo.

## Auto-link (ms, libcurl e SQLite do sistema)

| Caso | Mediana |
|---|---:|
| `--auto-link`, build (varredura e resoluções armazenadas) | 216.48 |
| `--package=libcurl --package=sqlite3`, build | 194.18 |
| `--lib=-lcurl --lib=-lsqlite3`, build | 194.01 |
| `--auto-link`, hit direto | 5.18 |

O auto-link custa ≈22 ms num build (varredura validada, duas consultas
armazenadas, confirmação pelo depfile do link). O hit de 5 ms é o do próprio
programa: numa medição separada de 30 execuções, o hit com auto-link (4.27 ms)
e com as flags manuais (4.30 ms) são iguais, e o binário sozinho leva 3.18 ms
para carregar libcurl e suas dependências.

## Decisões medidas

| Decisão | Medição | Resultado |
|---|---|---|
| Recibo direto antes dos estágios | hit com políticas 2.1–2.5 ms, igual ao padrão | políticas não custam nada num hit |
| CMI reprodutível no GCC | CMIs de compilações em segundos diferentes diferiam no byte 559 (`buildtime`); com `SOURCE_DATE_EPOCH` são idênticas | importadores reutilizados quando só corpos mudam |
| Paralelismo por grafo | 8 unidades 1887 → 362 ms; módulos 272 → 144 ms | `run_graph` com `--jobs` |
| Aquecimento intercalado no benchmark | uma 1ª versão mostrava `strict` 236 ms: o store do workspace criado por outro caso mudava o diretório de busca depois do aquecimento | aquecimento na mesma ordem das amostras; edições com conteúdo inédito (conteúdo alternado dava hit no binário) |

# Scripting: baseline com fixtures — 09/12/2026

Máquina: AMD Ryzen 9 5900X (24 threads), Linux 6.14.0-1020-oem. Host
compartilhado, sem isolamento de CPU. Compiladores: GCC 14.2.0 e Clang 23.1.2
(o `clang++` do PATH, instalado com o [llvmup](https://github.com/Fabio3rs/llvmup);
também o do `import std`, com a libc++ e seus módulos).
Launchers compilados em Release com o mesmo Clang 23.1.2:

- **atual**: `481603d` (lookup tracking, correções do passo 1, métricas),
  SHA-256 `a308fb88e3e01a99fc01e3f367cff7aefd52c2ee7afdd861e14d029d42a8f8c8`;
- **baseline**: `567458f` (antes do lookup tracking: varredura recursiva dos
  diretórios de busca), SHA-256 `6bf9acaee6480634bb56aa0becefd509edd30d452853a2eb8faab5354c12919a`.

Fonte: [scripting_benchmark.cpp](scripting_benchmark.cpp); dados brutos,
amostras, etapas e métricas por caso: [scripting-results.json](scripting-results.json).
Dois aquecimentos e dez amostras por caso e launcher. Cada amostra é o tempo de
parede de uma invocação completa (criação do processo até a saída, programa
trivial incluído). Os casos de um grupo e os dois launchers são intercalados
amostra a amostra, em ordem alternada; cada launcher tem seu próprio cache.
Valores em ms, mediana / p95.

## Script isolado (GCC 14)

| Cenário | atual | baseline |
|---|---:|---:|
| `source` frio (cache vazio) | 411.0 / 443.6 | 393.6 / 424.2 |
| `source` morno (`--rebuild`) | 346.2 / 371.0 | 335.1 / 359.2 |
| `source` edição do script | 351.2 / 375.5 | 338.8 / 351.7 |
| `source` hit | 2.78 / 2.96 | 2.90 / 3.16 |
| `strict` frio | 419.4 / 447.0 | 588.6 / 617.5 |
| `strict` edição do script | 361.9 / 377.1 | 539.8 / 569.9 |
| `strict` header editado | 360.4 / 388.9 | 527.9 / 556.8 |
| `strict` hit | 4.75 / 5.93 | 8.41 / 9.93 |
| rastreamento: edição do script | 412.1 / 468.1 | 571.3 / 617.6 |
| rastreamento: hit | 2.88 / 3.35 | 2.77 / 3.18 |
| `source`, o mesmo script numa pasta nova | 413.0 / 445.8 | 394.8 / 423.5 |

Com Clang 23 a forma é a mesma (`strict` hit 4.60 contra 9.09; edição em
`strict` 295.2 contra 466.1; pasta nova 454.9 contra 441.2).

## Pastas grandes e scripts vizinhos (GCC 14)

| Fixture | `strict` morno | `strict` hit | rastreamento morno |
|---|---:|---:|---:|
| 1.000 diretórios irrelevantes | 345.6 · 554.9 | 5.01 · 9.50 | 330.3 · 336.6 |
| 10.000 | 340.7 · 850.2 | 4.80 · 19.50 | 331.0 · 339.5 |
| 20.000 | 354.4 · 877.6 | 5.11 · **883.5** | 354.6 · 960.0 |
| 100.000 | 349.3 · 849.2 | 4.75 · **847.1** | 339.8 · 919.1 |
| repositório (`.git`, `build/`, vendor) | 338.3 · 515.9 | 4.40 · 8.09 | 399.6 · 568.9 |
| 1.000 scripts na pasta | 348.0 · 512.4 | 4.56 · 8.49 | 334.0 · 552.3 |

Medianas, atual · baseline. Acima de 20.000 diretórios a baseline desiste do
cache (`strict` "hit" = build completo). No atual, o custo não depende do tamanho
da árvore. Salvar um script vizinho (rename) mantém o `strict` hit no atual (4.54
com 100 scripts, 4.84 com 1.000); na baseline o hit vira build (496.4 / 505.9).
Os hits `source` e com rastreamento ficam entre 2.5 e 3.0 ms em todas as
fixtures, nos dois launchers.

## Módulos e `import std`

| Caso | atual | baseline |
|---|---:|---:|
| GCC: script editado, módulo compartilhado reutilizado | 149.5 / 156.7 | 365.3 / 375.7 |
| Clang: script editado, módulo compartilhado reutilizado | 128.8 / 134.2 | 344.8 / 366.6 |
| GCC: `strict` hit com módulos | 6.45 / 6.96 | 18.26 / 19.76 |
| Clang: `strict` hit com módulos | 17.49 / 19.48 | 29.63 / 30.90 |
| `import std`: frio (módulo `std` construído) | 2433.7 / 2665.6 | 2577.6 / 2705.0 |
| `import std`: script editado (`std` em cache) | 441.9 / 511.7 | 634.9 / 685.7 |
| `import std`: hit | 3.01 / 3.17 | 2.79 / 3.08 |
| `import std`: o mesmo script numa pasta nova | 607.8 / 676.6 | 805.6 / 878.0 |

## Para onde vai o tempo (atual, `--timings` e `--metrics`)

- **Pasta nova** (`import std`, 607.8 ms): identidade do compilador 158.6 ms, dos
  quais 105.8 ms de hash de 287 MiB da toolchain que já estava identificada em
  outra pasta; a chave inclui o diretório do script e o cwd. Com GCC: 61.9 ms. →
  Etapa 5.
- **`import std` editado** (441.9 ms): compilação da unidade 340.3 ms e link 48.4 ms
  (subprocessos: 417 ms); o launcher gasta 58 ms. Dentro disso, 12 ms de
  identificação do `clang-scan-deps` (dois `--version`) e 7.1 ms em `Module graph`,
  que roda `-print-library-module-manifest-path` e relê os fontes do `std` a cada
  build. → Etapas 5 e 8.3.
- **`strict` hit com módulos no Clang** (17.5 ms): 10.8 ms são a identificação do
  scanner (dois subprocessos) num hit. No GCC, sem esse passo, 6.45 ms. → Etapa 5.
- **`strict` hit** (4.75 ms): 3 manifests validados em 1.6 ms, com 206 lookups
  positivos e 276 negativos; nenhum hash e nenhum subprocesso.
- **Rastreamento morno no repositório** (399.6 ms, 61 ms acima de `source`): a
  varredura leva 66.9 ms, dos quais 30.3 ms no scanner e o resto no registro
  (hash de 329 arquivos/10.6 MiB, lookups). → Etapa 6.
- **Builds mornos**: `Dependency validation + publication` fica entre 30 e 40 ms
  em `strict` e também em `source` numa pasta nova (32 ms), além do compilador.
  A limpeza do cache custa 1–3 ms com estes caches pequenos.

## Erros de método encontrados e corrigidos

Registrados porque mudaram os números antes de serem corrigidos:

- **Cache compartilhado entre launchers.** Com o mesmo `format_version`, as chaves
  coincidem: o atual lia manifests gravados pela baseline (registros de
  diretório e as 10.000 entradas percorridas por ela). Isso produziu `strict` hits
  de 18 ms e builds após salvar um vizinho que não eram do atual. Agora cada
  launcher tem cache e configuração próprios.
- **Edições repetidas.** Cada cenário de edição tinha seu contador; dois cenários
  geravam o mesmo conteúdo e o segundo virava hit. Agora há um contador único, e
  a edição acontece uma vez por amostra, antes dos dois launchers.
- **Ordem fixa.** O atual rodava sempre antes da baseline, e os hits pareciam
  0.25 ms mais lentos. Numa sequência de 300 hits por launcher a diferença
  desapareceu (≈1.5 ms nos dois; 0.28 ms até o `exec` nos dois); a ordem agora
  alterna entre as amostras, e os hits ficaram equivalentes.

# Passo 3.1: identidade do compilador sem a pasta do script — 09/12/2026

A chave da identidade do compilador incluía as flags com `-iquote <pasta do
script>` e o cwd: cada pasta nova repetia as sondagens e o hash da toolchain
(62 ms com GCC, 159 ms com o Clang do `import std`, dos quais 106 ms de hash de
287 MiB). A pasta passou a ser acrescentada depois da descoberta, e o cwd só
entra na chave quando a descoberta lê um caminho relativo a ele.

Mesmo benchmark, grupos `isolated` e `std`, 6 amostras, 1 aquecimento; atual
contra `4ebf65a` (Release, Clang 23.1.2), mediana / p95 em ms:

| Caso | atual | `4ebf65a` |
|---|---:|---:|
| GCC: `source`, pasta nova | 366.0 / 373.3 | 429.1 / 439.8 |
| GCC: `source` morno (referência) | 362.9 / 381.8 | 362.1 / 371.1 |
| Clang: `source`, pasta nova | 288.4 / 312.7 | 456.4 / 466.7 |
| Clang: `source` morno (referência) | 293.4 / 326.1 | 291.9 / 315.5 |
| `import std`, pasta nova | 458.4 / 469.0 | 622.4 / 636.2 |
| `import std`, script editado (referência) | 457.2 / 484.0 | 454.2 / 482.2 |

Uma pasta nova agora custa o mesmo que um build morno. Hits (2.7–2.9 ms;
`strict` 4.5–5.0 ms) não mudaram: não passam pela descoberta.

# Passo 3.2: hashes da toolchain compartilhados entre conjuntos de flags — 09/12/2026

Flags novas (outro `.cxx.conf`, `-D`, `-O`, `-l`) mudam a chave da identidade
e exigem sondagens novas (macros, search paths, helpers, link), mas os
arquivos da toolchain eram lidos de novo. Agora os registros já calculados
com o mesmo driver são reaproveitados quando metadados e alvo de symlink
coincidem.

Caso novo no benchmark, `source new flags`: um `-D` nunca usado a cada
amostra. 6 amostras, atual contra o passo 3.1, mediana / p95 em ms:

| Caso | atual | passo 3.1 |
|---|---:|---:|
| GCC: `source new flags` | 367.7 / 372.2 | 381.5 / 401.1 |
| GCC: `source` morno (referência) | 322.1 / 339.3 | 331.3 / 351.9 |
| Clang: `source new flags` | 373.6 / 386.8 | 457.2 / 497.6 |
| Clang: `source` morno (referência) | 299.8 / 321.9 | 299.5 / 322.2 |

Com `--timings`, a identidade com flags novas leva 42–44 ms no GCC e 62–68 ms
no Clang: o hash caiu para menos de 1 ms (19 e 15 arquivos reaproveitados) e
quase tudo é das sondagens dependentes das flags (37 ms e 56–62 ms).
Hipótese descartada: guardar também as sondagens independentes das flags
(`--version`, `-dumpmachine`, `specs`, configuração do Clang). Elas rodam em
paralelo com as dependentes, que formam o caminho crítico; o ganho de parede
seria próximo de zero.

# Passo 3.3: identidade do `clang-scan-deps` e manifesto da libc++ guardados — 09/12/2026

A cada execução que consultava resultados de scan com Clang, o launcher
identificava o `clang-scan-deps` (`clang++ --version` e `clang-scan-deps
--version`, 10.8 ms), inclusive em `strict` hits. A cada build com `import
std`, perguntava `-print-library-module-manifest-path` ao Clang (7 ms em
`Module graph`). A escolha do scanner passou a ser guardada por identidade da
toolchain, revalidada pelo `stat` das pastas consultadas e do scanner. O
caminho do manifesto virou uma sondagem paralela da descoberta do compilador.

Grupos `modules` e `std`, 8 amostras, 2 aquecimentos; atual contra o passo 3.2,
mediana / p95 em ms (host mais carregado que nas medições anteriores):

| Caso | atual | passo 3.2 |
|---|---:|---:|
| Clang: `strict` hit com módulos | 7.27 / 9.88 | 20.25 / 24.15 |
| GCC: `strict` hit com módulos (referência) | 6.82 / 7.28 | 6.65 / 7.14 |
| Clang: script editado, módulo reutilizado | 127.0 / 145.3 | 141.6 / 160.1 |
| `import std`: script editado | 499.7 / 520.0 | 515.3 / 542.2 |
| `import std`: pasta nova | 496.3 / 516.5 | 533.6 / 558.5 |
| `import std`: frio | 2826.3 / 2915.7 | 2787.5 / 2934.1 |

O `strict` hit com módulos no Clang agora custa o mesmo que no GCC. No caso
frio, a diferença está em `Unit compilation` (2531 contra 2485 ms, o Clang
compilando o módulo `std`). As etapas do launcher ficaram iguais ou menores, e
`Module graph` caiu de 8.6 para 0.1 ms.

Hipótese descartada: registrar o `clang-scan-deps` pelo conteúdo. O binário do
LLVM 23 tem 72 MB. Pela taxa de hash medida no caso frio (331 MiB em 226 ms),
seriam cerca de 45 ms a cada identificação. É uma estimativa: a diferença no
caso frio da primeira medição (+46 ms) não foi isolada desse custo. Basta o `stat`: qualquer mudança só repete a sondagem
(11 ms), e a checagem de versão decide.

# Passo 4: limpeza do cache amortizada — 09/12/2026

Antes, todo build percorria o cache inteiro antes do `exec`, mesmo bem abaixo
do limite: cerca de 11 µs por script em cache. Agora cada build soma os bytes
que publicou em `metadata/collection`. A varredura completa só roda quando
esses bytes chegam a 1/16 do limite, quando a última passou de 24 h, ou sem um
estado válido.

Grupo novo, `cache N`: um script editado a cada amostra, com N binários
sintéticos (4 KiB cada, bem abaixo do limite) de outros scripts no cache. Duas
variantes: coleta adiada, e coleta devida (estado removido antes de cada
amostra). 8 amostras, 2 aquecimentos; atual contra o passo 3, mediana / p95 em
ms, com a etapa `Cache cleanup` (que inclui remover o diretório temporário do
job):

| N | caso | atual | `Cache cleanup` | passo 3 | `Cache cleanup` |
|---:|---|---:|---:|---:|---:|
| 1.000 | coleta adiada | 324.3 / 334.0 | 0.28 | 331.9 / 348.4 | 10.86 |
| 1.000 | coleta devida | 327.3 / 333.1 | 11.01 | 329.7 / 334.1 | 11.12 |
| 10.000 | coleta adiada | 324.2 / 328.5 | 0.29 | 433.0 / 462.5 | 108.79 |
| 10.000 | coleta devida | 435.9 / 447.6 | 109.65 | 433.5 / 445.0 | 109.81 |
| 50.000 | coleta adiada | 332.2 / 376.3 | 0.30 | 871.5 / 910.7 | 542.56 |
| 50.000 | coleta devida | 875.0 / 915.9 | 545.30 | 880.2 / 941.0 | 549.43 |

Um build comum não depende mais do tamanho do cache. A coleta, quando devida,
custa o mesmo de antes. No grupo `isolated` (GCC), os casos ficaram iguais ao
passo 3, dentro do ruído (`source` hit 2.58 contra 2.65; `strict` hit 4.66 contra
4.49; edição 321.5 contra 319.4).

Corrigido no caminho: a primeira versão gravava o estado com `atomic_write`
(dois `fsync`), e a etapa ficou em 1.7 ms contra 0.3 ms antes, mesmo num cache
vazio. O estado é só uma pista. Perdido ou corrompido num crash, ele fica
inválido e o próximo build coleta. Por isso agora é gravado com rename e sem
`fsync`.

# Passo 5: `modules = auto` e `import std` sem flags — 10/12/2026

O teste léxico agora roda em toda execução, inclusive nos hits, para decidir
o `modules = auto`. Medido contra o passo 4 (grupos `isolated` com GCC e
`modules`, 6 amostras, mediana / p95 em ms):

| Caso | atual | passo 4 |
|---|---:|---:|
| `source` hit | 2.97 / 3.17 | 2.86 / 3.16 |
| `strict` hit | 5.08 / 5.82 | 5.08 / 5.49 |
| rastreamento: hit | 3.07 / 3.51 | 3.01 / 4.10 |
| `source` edição | 348.2 / 366.7 | 353.8 / 361.8 |
| módulos: hit | 2.98 / 4.72 | 3.12 / 4.41 |
| módulos: `strict` hit | 6.89 / 7.32 | 6.96 / 7.60 |

As diferenças ficam dentro do ruído. Com um script de 21 KB (400 funções),
300 hits seguidos levaram 2.45–2.57 ms por execução nos dois launchers.

Com a configuração global `compiler = "<clang++ 23>"` e `cxxflags =
["-stdlib=libc++"]`, o `teste.cpp` do objetivo roda com `./teste.cpp`. A
primeira execução constrói o módulo `std` (~2.4 s, uma vez por toolchain); um
script novo que importa `std` leva ~440 ms; o hit, 3 ms. Um `import std` dentro
de um header (invisível ao teste léxico) custa uma compilação tradicional que
falha (os erros não aparecem) e uma varredura antes do build com módulos;
`modules = true` no `.cxx.conf` do script evita essa primeira tentativa.

# Passo 6.5: perfil do compilador (`--time-trace`) — 10/12/2026

Investigação dos ~300–400 ms de compilação de um script que importa `std` já
construído (Clang 23.1.2, libc++, `-O0`):

```cpp
import std;
int main(){std::println("x {}", 1);}
```

A compilação isolada (o mesmo comando do launcher, 3 execuções) leva 0.37–0.40
s e 147 MB de RSS. Com `-ftime-trace` (totais por categoria, que se sobrepõem):

| Etapa | ms |
|---|---:|
| `ExecuteCompiler` (total) | 435 |
| Frontend | 353 |
| instanciação de funções (`PerformPendingInstantiations`) | 268–273 |
| satisfação de constraints | 158 |
| instanciação de classes | 32 |
| parsing do próprio script | 18 |
| carga da BMI do `std` (`Module Load` / `ReadAST`) | 2.6 |
| Backend (geração de código e otimização `-O0`) | 79 |

A BMI do `std` (37 MB) carrega em 2.6 ms. O custo está em instanciar
`std::format`/`std::println` para os tipos do script, o que nenhuma BMI
guarda, e em gerar o código dessas instanciações. É trabalho do próprio
script: o launcher só o evita não recompilando (o hit custa 3 ms). Uma
alternativa seria pré-instanciar trechos comuns do `<format>` num artefato
compartilhado, mas dependeria dos tipos e formatos usados. Não foi feita.

No mesmo build, o link de dois objetos com a libc++ leva ~50–60 ms, com o `ld`
padrão. É candidato da Etapa 9.2 (linker).

# Passo 6.2: assinatura de dependências — 10/12/2026

Antes, a chave do scan guardado incluía o hash do texto inteiro do fonte, então
qualquer edição refazia o scan. Agora a chave usa a assinatura de dependências:
as linhas de diretiva e de `module`/`import`, cada uma com o número da linha
física (ver README). O fonte deixa de estar entre os inputs validados do
resultado. Uma edição do corpo reaproveita o scan; os headers continuam
validados como antes.

Não há assinatura, e o texto inteiro continua na chave, nestes casos:

- `_Pragma`, `__pragma` ou `__COUNTER__` no texto;
- comentário de bloco ou raw string sem fechamento;
- `import`/`module` continuado na linha seguinte.

Em todos eles o resto do texto pode alterar o estado do pré-processador, ou o
lexer do launcher pode divergir do compilador.

Uma versão anterior procurava `__LINE__` e `#line` no texto do script. Ela foi
trocada pelos números de linha na assinatura, porque não cobria uma macro de
header que expande para `__LINE__` e é usada num `#if` do script. O custo da
troca é que inserir linhas acima de uma diretiva refaz o scan.

`--timings` de uma edição de `import std` (Clang 23, libc++):
`Dependency scan` foi de 12.0–17.7 ms para 0.7–1.0 ms.

Benchmark contra o passo 5 (15 amostras, ordem alternada, medianas em ms;
dados em `scripting-results-step6.json`):

| Caso | Passo 5 | Passo 6.2 |
|---|---:|---:|
| módulos g++-14, script editado | 138.9 | 124.5 |
| módulos clang++, script editado | 110.8 | 100.5 |
| `import std`, edição | 439.8 | 423.2 |
| hits (módulos, std, repositório) | 2.8–6.7 | 2.9–6.5 |
| repositório, `--rebuild` com rastreamento | 406.5 | 405.5 |

Os hits e os casos com `--rebuild` não mudam: neles o scan já não rodava ou
continua rodando por causa do `--rebuild`.

## 6.1, 6.3 e 6.4: avaliados, não implementados

- **Plano persistido (6.1).** Depois da 6.2, as etapas que um plano guardado
  evitaria custam, numa edição: `Dependency scan` ~1 ms, `Module graph` 0.08 ms
  e `Build planning` 0.09 ms. Num hit, o binário é encontrado antes de qualquer
  plano (~3 ms no total). A resolução de pacotes já tem cache próprio. Um
  formato novo, com versionamento e invalidação, economizaria menos de 1 ms.
  Não foi feito.
- **Caches internos do scanner (6.3).** O `clang-scan-deps` não expõe nenhuma
  forma de persistir entre processos o cache de diretivas ou de filesystem. O
  roteiro também proíbe serializar estruturas internas do LLVM. Com a 6.2, o
  scanner só roda quando as diretivas ou os headers mudam; nesse caso, todas as
  unidades passam por um único processo, numa compilation database. Não foi
  feito.
- **Artefatos intermediários (6.4).** Objetos, BMIs (Clang e GCC) e PCH já são
  reutilizados. No perfil da 6.5, a BMI do `std` carrega em 2.6 ms. O tempo da
  unidade está na instanciação e na geração de código do próprio script, que
  nenhum artefato persistível evita sem depender dos tipos usados. A
  `PrecompiledPreamble` do clangd serve à análise, não à geração de código. O
  maior custo restante do launcher numa edição é o link (~50–60 ms), tema da
  Etapa 9. Nenhum artefato novo foi adicionado.

# Fachadas de módulos para bibliotecas existentes (roteiro 2)

## Etapa 1.1: baseline (`d62fb30`, antes do gerador)

Ambiente: g++-14, clang++ 23.1.2, 10 amostras e 2 aquecimentos por caso, sem
outra carga na máquina. Dados completos em
`scripting-results-modgen-baseline.json`. Todos os testes existentes passam:
ctest 6/6 em 112 s, e o build com GCC 14 sai sem avisos.

| Caso (mediana / p95, ms) | g++-14 | clang++ |
|---|---:|---:|
| script isolado, frio | 355.9 / 359.9 | 395.9 / 400.3 |
| script isolado, quente (`--rebuild`) | 297.0 / 302.1 | 250.7 / 258.8 |
| script isolado, edição | 300.6 / 302.6 | 249.7 / 255.8 |
| hit direto (`source`) | 2.59 / 2.87 | 2.59 / 2.79 |
| hit `strict` | 4.39 / 4.62 | 4.28 / 4.51 |
| módulo compartilhado, script editado | 109.4 / 111.7 | 88.4 / 89.9 |
| hit com módulos / `strict` | 2.60 / 5.89 | 2.62 / 6.11 |
| `import std` frio / edição / hit | — | 2233.5 / 372.9 / 2.62 |

Os casos com 100 e 1.000 scripts vizinhos mantêm os hits entre 2.3 e 2.7 ms
(`strict`: 3.9 a 4.4 ms). A coleta de cache "due" com 50.000 entradas leva
828 ms; a mesma coleta adiada, 306 ms.

## Provas de conceito (antes de qualquer mudança no código)

Feitas em um diretório temporário próprio, com builds e instalações separados.
Os repositórios de entrada não foram modificados:
- xlnt em `5e903160` (1.7.0). O checkout já tinha submódulos modificados e
  arquivos não rastreados antes dos testes. O `git status` é o mesmo antes e
  depois.
- CppRequests em `5786127`, limpo.

O xlnt foi compilado em C++23 com g++-14 (biblioteca compartilhada). O
CppRequests foi compilado com módulos, POCO e nlohmann/json.

**Volume do AST JSON** (`clang -fsyntax-only -Xclang -ast-dump=json`):

| TU | completo | `-skip-function-bodies` | tempo / RSS do clang |
|---|---:|---:|---:|
| `xlnt/xlnt.hpp` | 818 MB | 465 MB | 1.6 s / 137 MB |
| 7 headers do CppRequests | 1845 MB | 894 MB | 2.6 s / 168 MB |

- **O DOM não serve.** O parser JSON do launcher monta um DOM com limite de 64
  níveis. A profundidade chega a 75 no xlnt e a 123 no CppRequests, e o
  tamanho também inviabiliza um DOM.
- **Estado do dumper.** O JSONNodeDumper escreve `file` e `line` só quando
  mudam, na ordem do documento. Os nós pulados também contam, e o `file` de
  `includedFrom` não altera o estado. Um leitor especializado tem de percorrer
  tudo e só materializar o escopo de namespace.
- **Leitor em streaming.** Com pipe e lendo enquanto o clang escreve, o
  protótipo leva 1.6 s no xlnt e 2.2 s no CppRequests, no total.
- **`-ast-dump-filter`.** Reduz o xlnt para 24 MB, mas exige conhecer os
  namespaces. Não serve para o CppRequests (namespace global e vários
  namespaces). Hipótese rejeitada como mecanismo principal.

**Regras confirmadas pelo AST:**
- Ligações por id: `UsingShadowDecl.target` e
  `UsingDirectiveDecl.nominatedNamespace`.
- Enumeradores de enum sem escopo precisam de using-declaration própria.
- Namespaces inline são escritos `export namespace a::inline v1`.
- Deduction guides aparecem como `FunctionTemplateDecl "<deduction guide
  for X>"` e acompanham o template.
- `const` não inline em escopo de namespace tem linkage interno e não pode ser
  exportado.
- O `std` não é reexportado. O importador inclui ou importa o `std` para usar
  operadores dele: o `operator!=` de `std::string` não é visível só com o
  `import`.

**Validação dos protótipos:**
- **xlnt.** Fachada de 124 nomes. Um consumidor via `import` cria, grava e
  relê XLSX com células, fórmula, estilos, data, range, merge e leitura em
  streaming. Funciona com clang 23 e g++-14, e também com TUs mistas (header e
  módulo).
- **CppRequests.** O conjunto de nomes gerado é igual ao do módulo manual (168
  = 168, com os mesmos tipos de dependência pedidos explicitamente). Os 4
  testes de `tests/consumers/modules` passam com a interface gerada (clang),
  usando servidor HTTP local.

**Limitações encontradas:**
- **`streaming_workbook_writer` do xlnt.** Grava a pasta padrão sem as células,
  tanto com `#include` quanto com o módulo. É comportamento da biblioteca, e o
  teste usa o reader.
- **GCC 14 no CppRequests.** O módulo manual dá ICE na variante com json
  (limitação documentada no próprio CppRequests). O gerado falha antes, com o
  bug de CTAD em class template redeclarado em outro namespace, reproduzido na
  fixture.

**Problemas que já existiam no launcher** (não são do subsistema novo):
1. **`__has_include` desativa o cache.** Um header fora do sistema com
   `__has_include` (`xlnt/internal/features.hpp`) faz o cache de objeto e de
   binário ser contornado ("opaque lookup"). Todo hit de um script que usa o
   xlnt, por header ou por módulo, recompila: 1.0 a 1.15 s.
2. **Sem rpath para prefixo privado.** A biblioteca compartilhada num prefixo
   privado compila e linka, mas o programa não a encontra em execução.
3. **Diagnóstico pouco útil com umask 002.** Um ancestral do cache com escrita
   de grupo é recusado (comportamento correto), mas a mensagem não sugere a
   correção.

# Descoberta automática de módulos — 10/12/2026

AMD Ryzen 9 5900X, Linux 6.14, GCC 14.2, clang++ do sistema e Clang 23.1.2
(libc++ para `import std`). `benchmarks/scripting_benchmark.cpp`, com 10
amostras e 2 aquecimentos por caso. Na comparação, o launcher de antes
(`debb258`) e o atual rodam intercalados amostra a amostra, cada um com seu
cache. Os resultados completos estão em `discovery-compare-results.json` e
`discovery-results.json`.

```sh
cxx_execute benchmarks/scripting_benchmark.cpp build/cxx_execute \
  --baseline <cxx_execute de debb258> --groups isolated,siblings,modules,std \
  --scripts 100,1000 --gcc g++-14 --clang clang++ --std-clang <clang 23>
cxx_execute benchmarks/scripting_benchmark.cpp build/cxx_execute \
  --groups discovery --gcc g++-14 --clang clang++ --std-clang <clang 23>
```

## Sem regressão nos casos existentes (mediana, ms)

| Caso | antes | agora |
|---|---:|---:|
| g++-14 source hit | 2,70 | 2,68 |
| g++-14 strict hit | 4,39 | 4,50 |
| clang++ source hit | 2,56 | 2,83 |
| 1000 scripts irmãos, source hit | 2,55 | 2,67 |
| 1000 scripts irmãos, strict hit | 4,36 | 4,22 |
| módulos g++-14 (`--source`), hit | 2,66 | 2,52 |
| módulos clang++, script editado | 122,37 | 104,08 |
| `import std`, hit | 2,60 | 2,75 |
| `import std`, frio (módulo std construído) | 2245,95 | 2243,09 |
| g++-14 source cold | 370,95 | 371,68 |
| clang++ source cold | 518,19 | 540,19 |

As diferenças nos hits (±0,3 ms) estão dentro do ruído das amostras
intercaladas. Um hit direto não monta plano nem consulta módulos: são 0
subprocessos e 0 buscas. O único custo novo é no frio do Clang, cerca de
+20 ms (+4%): as sondagens de capacidades de módulos (compilar e importar um
módulo de teste) rodam uma vez por toolchain e depois ficam guardadas com a
identidade do compilador. No GCC elas cabem no tempo das outras sondagens
paralelas.

## Descoberta (mediana, ms; sem `--modules`, `--source` ou `--package`)

| Caso | g++-14 | clang++ | Subprocessos | Buscas / índices construídos / consultas ao pkg-config |
|---|---:|---:|---|---|
| módulo local, cadeia de 2, entre 1000 scripts irmãos, frio | 189,8 | 498,0 | 31 / 33 | 2 / 0 / 0 |
| módulo local, hit | 2,01 | 2,53 | 0 | 0 / 0 / 0 |
| módulo local, strict hit | 5,65 | 6,03 | 0 | 2 / 0 / 0 |
| interface local editada | 58,2 | 148,0 | 2 / 3 | 1 / 0 / 0 |
| módulo de pacote (pkg-config), hit | 2,57 | 2,68 | 0 | 0 / 0 / 0 |
| módulo de pacote, strict hit | 8,53 | 8,79 | 0 | 1 / 0 / 0 |
| módulo de pacote, script novo (BMI reutilizada) | 131,6 | 135,1 | 4 / 3 | 1 / 1 / 0 |
| `modules find` (índice de pacotes reutilizado) | 8,73 | 9,14 | 0 | 1 / 1 / 0 |
| auto-link `auto`, script novo com sqlite3 (link falha, acha o pacote, refaz) | 112,6 | 196,4 | 3 | — |
| auto-link `auto`, edição com a dica | 56,9 | 95,7 | 1 | — |
| `import std` + módulo local + pacote (Clang 23, libc++), frio | — | 2409 | 46 | 3 / 2 / 4 |
| idem, edição do script | — | 410,5 | 2 | 3 / 0 / 0 |
| idem, hit | — | 2,89 | 0 | 0 / 0 / 0 |

Decisões medidas:

- **Índice do pkg-config.** Ele é construído uma vez e depois validado por
  `stat`. As 4 consultas ao `pkg-config` (só os `.pc` que declaram módulos)
  acontecem apenas no frio. Um script novo que importa um módulo de pacote
  paga a varredura, a busca (5 ms), a compilação do próprio objeto e o link;
  a BMI do pacote vem do store global.
- **Índice do diretório do script.** É o "1 índice construído" do script novo
  e do `modules find`. Ele é refeito quando o diretório muda, o que no
  benchmark acontece porque cada amostra cria subdiretórios. Listar 1000
  entradas para achar `*.modules.json` custa cerca de 6 ms e só ocorre em
  builds, nunca num hit.
- **Strict hit.** Revalida o recibo com todos os insumos e refaz a busca de
  provedores (0,03 ms para o local, 1,8 ms para o pacote), sem subprocessos.
- **Auto-link preguiçoso.** Custa um link que falha antes de achar o pacote.
  A dica deixada pelo build bem-sucedido faz a edição seguinte começar já com
  auto-link (57 ms contra 113 ms no GCC).
- **Cold no benchmark.** Um caso frio remove o cache inteiro a cada amostra.
  Por isso fica num grupo próprio: na primeira medição, ele deixava frios os
  casos seguintes do mesmo grupo.

# cxx_make_module: AST com prefixo pré-compilado — 10/12/2026

A mesma máquina, com Clang 23.1.2 para o AST. `benchmarks/ast_pch_benchmark.py`
roda 5 amostras e 1 aquecimento por variante; os resultados completos estão em
`ast-pch-results.json`. As bibliotecas são as dos testes reais:

- xlnt 1.7.0 (`5e903160`), instalado por `cxx_make_module --build-install` a
  partir do checkout local, sem modificá-lo;
- CppRequests `5786127` (com POCO e nlohmann/json), nas duas configurações do
  teste real: os 7 headers com o prelude, e os mesmos com os 6
  `--export-dependency` do módulo manual.

```sh
g++-14 -O2 -std=c++23 -Iinclude -Isrc benchmarks/ast_dump_reader.cpp \
  build/libcxx_execute_lib.a -o build/ast_dump_reader
python3 benchmarks/ast_pch_benchmark.py --tool build/cxx_make_module \
  --reader build/ast_dump_reader --clang <clang 23> \
  --xlnt <prefixo do xlnt> --cpprequests <prefixo do CppRequests>
```

O mesmo Clang roda as variantes 1 a 4, e a saída vai por pipe para
`ast_dump_reader`, que lê o dump com o leitor em streaming do gerador. O tempo
do leitor é a CPU da sua thread, sem a espera pelo Clang. A PCH das variantes
3 e 4 é construída a partir do prefixo que o `cxx_make_module` escolheu.

**Equivalência.** O inventário é o conjunto de declarações do pacote em escopo
de namespace, com todos os campos que a fachada lê exceto os ids (que são
endereços). Em cada biblioteca, as variantes 1 a 4 dão o mesmo inventário, com
o mesmo digest. A interface gerada é idêntica com e sem o prefixo, e
`--ast-pch=verify` passa. No CppRequests com dependências, a comparação com o
módulo manual continua com 168 nomes em comum e nenhuma diferença.

## xlnt (14 de 14 headers externos pré-compilados)

| Variante | JSON | Clang (mediana / p95) | Leitor (CPU) | RSS do Clang | Declarações do pacote |
|---|---:|---:|---:|---:|---|
| 1. AST completo | 824 MB | 2,41 / 2,42 s | 1,42 s | 178 MB | 417 (`e16bbcd9`) |
| 2. `-skip-function-bodies` (antes) | 471 MB | 1,54 / 1,57 s | 0,90 s | 133 MB | 417 (`e16bbcd9`) |
| 3. PCH | 36,9 MB | 0,51 / 0,52 s | 0,07 s | 138 MB | 417 (`e16bbcd9`) |
| 4. PCH + skip | 30,7 MB | 0,49 / 0,49 s | 0,07 s | 135 MB | 417 (`e16bbcd9`) |

Construir a PCH custa 0,64 s, gera 14 MB e usa 155 MB de RSS.

## CppRequests (18 de 18 headers externos pré-compilados)

| Variante | JSON | Clang (mediana / p95) | Leitor (CPU) | RSS do Clang | Declarações do pacote |
|---|---:|---:|---:|---:|---|
| 1. AST completo | 1848 MB | 4,92 / 5,03 s | 3,05 s | 256 MB | 201 (`d21ee775`) |
| 2. `-skip-function-bodies` (antes) | 898 MB | 2,35 / 2,46 s | 1,50 s | 165 MB | 201 (`d21ee775`) |
| 3. PCH | 23,6 MB | 0,79 / 0,81 s | 0,04 s | 191 MB | 201 (`d21ee775`) |
| 4. PCH + skip | 4,5 MB | 0,62 / 0,63 s | 0,01 s | 175 MB | 201 (`d21ee775`) |

Construir a PCH custa 1,19 s, gera 25 MB e usa 229 MB de RSS.

Com os 6 `--export-dependency`, `nlohmann/json.hpp` e `curl.h` ficam no dump,
e 16 de 18 headers vão para a PCH. A variante 4 cai para 370 MB e 1,06 s; a
variante 2 continua em 898 MB e 2,31 s.

## Ponta a ponta (`cxx_make_module --no-validate`, mediana / p95)

| Biblioteca | `--ast-pch=off` (antes) | PCH construída (1ª vez) | PCH reutilizada | Empate |
|---|---:|---:|---:|---:|
| xlnt | 1,60 / 1,60 s | 1,38 / 1,42 s | 0,60 / 0,61 s | 1ª execução |
| CppRequests | 2,39 / 2,47 s | 2,07 / 2,12 s | 0,77 / 0,79 s | 1ª execução |
| CppRequests com dependências e `--compare` | 4,69 / 4,73 s | 4,54 / 4,59 s | 3,58 / 3,68 s | 1ª execução |

Custo amortizado por execução, com a PCH construída uma vez:

| Execuções | 1 | 2 | 5 | 10 |
|---|---:|---:|---:|---:|
| xlnt | 1,38 s | 0,99 s | 0,75 s | 0,68 s |
| CppRequests | 2,07 s | 1,42 s | 1,03 s | 0,90 s |

Com a PCH reutilizada, o tempo se divide assim. No xlnt: pré-processamento
para a análise, 90 ms; segunda passagem da prova, 86 ms (em paralelo com o
dump); validação da PCH pelo manifesto, 1 ms; dump, 450 ms. No CppRequests:
115, 115, 1 e 591 ms. O RSS máximo fica igual ao de antes (135 e 175 MB),
mais o da construção da PCH quando ela acontece (155 e 229 MB).

## Decisões medidas

- **Ganho na primeira execução.** Mesmo pagando a construção da PCH, a
  primeira execução já é mais rápida, porque o dump completo custa mais que
  construir a PCH e fazer o dump reduzido. Por isso `auto` é o padrão: há
  evidência de preservação semântica (inventário, interface, `verify`,
  comparação com o módulo manual, testes de regressão) e ganho em todos os
  casos.
- **Prova por tokens, não por heurística.** A primeira versão rejeitava todo
  header externo que lesse uma macro definida antes pelo contexto do pacote.
  No xlnt, ela parou em 6 de 14: o `<cstring>` do GCC 14 relê o
  `<bits/version.h>` fora do include guard e redefine as macros
  `__glibcxx_want_*`, sem efeito líquido. Comparar os tokens pré-processados
  da unidade reordenada com os da original é exato e custa uma passagem do
  pré-processador (86 a 115 ms). Com isso, 14 de 14 headers vão para a PCH.
- **Prefixo não contíguo.** Um header que não pode mudar de lugar (uma
  dependência reexportada, uma configuração por macro) fica onde está, e os
  seguintes ainda podem ir para a PCH. A prova cobre a ordem resultante. No
  CppRequests com dependências, isso dá 16 de 18 em vez de 14.
- **Localização de dependências.** Achar os headers pelo texto evita uma
  segunda PCH na primeira execução: o caso com dependências caiu de 7,37 s
  para 4,54 s. O dump filtrado através da PCH continua como recurso para
  nomes formados por macro.
- **O que a prova não cobre.** Com a PCH, o código do pacote que vem antes de
  um include externo passa a ver as declarações desse header. Isso afeta
  apenas uma chamada não dependente, no tipo de uma declaração, cujo conjunto
  de overloads o header estende. `--ast-pch=verify` compara os resultados, e
  os casos medidos não mostram diferença.
