# cxx_execute

Executor de scripts C++ para Linux, com GCC/Clang, PCH nativa e cache persistente.
O launcher usa o compilador instalado e substitui seu processo pelo programa
compilado. Não há daemon, interpretador, shell de compilação ou runtime próprio.

## Compilar, testar e instalar

Requisitos: Linux, compilador C++23, CMake 3.20+ e um gerador de build.
Testes de integração e benchmarks são scripts C++ executados pelo próprio
`cxx_execute`, sem Python. O launcher implementa SHA-256 próprio
(`src/sha256.cpp`), com instruções SHA-NI selecionadas em tempo de execução
e fallback portátil; o build não baixa dependências nem usa bibliotecas
criptográficas externas. Os scripts de teste e benchmark usam o PicoSHA2
incorporado em `third_party/picosha2`, com revisão e licença.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
export PATH="$PWD/build:$PATH"
ctest --test-dir build --output-on-failure
cmake --install build --prefix "$HOME/.local"
```

Inclua `~/.local/bin` no `PATH`. Para escolher o compilador do **launcher**, use
`-DCMAKE_CXX_COMPILER=g++` ou `clang++` em um diretório de build separado. O
compilador dos **scripts** é escolhido em tempo de execução. Use
`-DENABLE_TESTS=OFF` para desativar os testes e
`-DENABLE_SANITIZERS=ON` para instrumentar o launcher durante desenvolvimento.

```cpp
#!/usr/bin/env -S cxx_execute
#include <iostream>

int main(int argc, char** argv) {
    std::cout << "Hello from C++!\n";
    for (int i = 1; i < argc; ++i)
        std::cout << "arg: " << argv[i] << '\n';
}
```

```bash
chmod +x hello.cpp
./hello.cpp foo bar
cxx_execute hello.cpp foo bar
CXX=clang++ cxx_execute examples/print.cpp
```

O modo C++23 não garante que a biblioteca padrão tenha todas as funcionalidades.
Por exemplo, o GCC 13 instalado no ambiente de desenvolvimento não fornece
`<print>`; o Clang 21 com libstdc++ 14 fornece. O agregador padrão só inclui
`<print>` e `<format>` quando disponíveis. Não há implementação substituta.

## CLI e argumentos

```bash
cxx_execute --compiler clang++ --verbose --timings hello.cpp
cxx_execute --no-pch hello.cpp
cxx_execute --pch-default hello.cpp
cxx_execute --pch prefix.hpp hello.cpp
cxx_execute --rebuild hello.cpp
cxx_execute --rebuild-pch hello.cpp
cxx_execute --cxxflag=-O2 --cxxflag=-Wall --ldflag=-fuse-ld=lld --lib=-lm -- hello.cpp arg1
cxx_execute cache stats
cxx_execute cache clean
```

`--cppflag`, `--cxxflag`, `--ldflag` e `--lib` recebem **um argumento** cada e
podem ser repetidos. Opções de dois argumentos podem usar duas ocorrências,
por exemplo `--cppflag=-include --cppflag='header com espaços.hpp'`.

Tudo após o caminho do script pertence ao programa, inclusive `--help` e
`--version`. `--` encerra as opções do launcher; use-o para arquivos começando
com hífen ou chamados `cache`. `argv[0]` mantém a grafia fornecida para o script.
O código de saída e os sinais do programa são os do próprio executável.
Erros do launcher usam 2; erros de compilação preservam o status do compilador;
compilador ausente usa 127 e falha ao executar o binário usa 126.

O shebang requer `/usr/bin/env` com suporte a `-S` e está sujeito ao limite de
comprimento do kernel. Prefira um shebang curto e a configuração adjacente.
Arquivos sem shebang também funcionam.

## Configuração e flags

Arquivo global: `$XDG_CONFIG_HOME/cxx_execute/config.conf`, com fallback em
`~/.config/cxx_execute/config.conf`. Configuração de `hello.cpp`:
`hello.cpp.cxx.conf`, carregada automaticamente. Não há busca por arquivos em
diretórios ancestrais.

```text
compiler = "g++"
standard = "c++23"
optimization = "0"
pch = false
cache = "source"
cache_size_mb = 2048
cppflags = []
cxxflags = ["-pipe"]
ldflags = []
ldlibs = []
# pch_header = "prefix.hpp"
```

O formato é próprio, pequeno e estrito; **não é um parser TOML**. Aceita strings
entre aspas, arrays de strings em uma linha, booleanos e inteiros. Comentários
começam com `#` fora de strings. Aspas duplas permitem `\n`, `\r`, `\t`, `\\`
e `\"`; aspas simples são literais. Chaves desconhecidas, repetidas e valores
inválidos são erros com arquivo e linha. `cache_size_mb` é global, em MiB.

Precedência do compilador: `--compiler` → `CXX` → configuração adjacente →
global → primeiro disponível entre `c++`, `g++` e `clang++`.

Flags são concatenadas: padrões (`-std=c++23 -O0`) → global → adjacente →
ambiente → CLI. Em cada configuração, `cppflags` precede `cxxflags`. A ordem das
ocorrências de CLI é preservada entre flags de pré-processamento e compilação.
As regras de conflitos continuam sendo as do compilador; não há deduplicação.
`standard` e `optimization` selecionam os padrões iniciais; opções `-std` e `-O`
nas listas de flags, no ambiente ou na CLI são posteriores a esses padrões.

A reutilização do executável é escolhida com `--cache=MODO` ou com a chave
`cache = "MODO"` (global ou em `hello.cpp.cxx.conf`; a CLI prevalece sobre a
configuração do script, que prevalece sobre a global):

| Modo | Reutiliza quando | Verifica no hit |
| --- | --- | --- |
| `off` | nunca: compila a cada execução, sem publicar o binário | — |
| `exists` | existe o último binário construído ou usado para este caminho de script e estas opções | só o binário; **o fonte não é lido** |
| `source` (padrão) | o conteúdo do script e as opções são os mesmos | só o binário |
| `strict` | além disso, headers, bibliotecas e toolchain não mudaram | todas as dependências observadas |

Em `source` e `exists`, alterações em headers, bibliotecas ou no compilador não
são vistas: use `--rebuild` (ou `--rebuild-pch` para regenerar também a PCH),
ou o modo `strict`. `exists` também ignora edições do próprio script; serve para
execuções repetidas de um script estável. Sem binário válido, comporta-se como
`source`. `strict` valida as dependências a cada execução e custa mais (≈7 ms
contra ≈2 ms por hit nas medições deste projeto). A antiga chave
`validate_external_dependencies = true|false` equivale a `cache = "strict"` ou
`"source"`. Mudanças nas flags, na seleção de compilador/PCH, no cwd e no
ambiente relevante à compilação alteram a chave em todos os modos. Argumentos
do programa não alteram essa chave.

| Variável | Uso |
| --- | --- |
| `CXX` | Executável e argumentos adicionais; `--compiler` substitui ambos |
| `CPPFLAGS` | Pré-processamento, aplicado ao fonte e à PCH |
| `CXXFLAGS` | Compilação, aplicado ao fonte e à PCH |
| `LDFLAGS` | Opções de link, após o fonte |
| `LDLIBS` | Bibliotecas, após as opções de link |

Valores de ambiente aceitam palavras separadas por espaços, aspas simples ou
duplas e escapes com barra invertida fora de aspas simples. Não há expansão de
`$VAR`, `~`, glob, redirecionamento, substituição de comandos ou shell. Aspas
incompletas são rejeitadas. Por exemplo:

```bash
CPPFLAGS='-I"include com espaços" -DNAME="valor com espaços"' \
CXXFLAGS='-O2 -Wall -Wextra' LDLIBS='-pthread' cxx_execute hello.cpp
```

`--compiler` e `compiler` recebem um caminho/nome de executável, sem argumentos
embutidos. `CXX='ccache g++'` é uma cadeia de invocação opaca e executa sem cache
persistente da ferramenta. Caminhos relativos nas flags são relativos ao cwd
original. `pch_header` em configuração é relativo ao arquivo de configuração;
`--pch` é relativo ao cwd.

Se o compilador não reconhecer `c++23`, o padrão automático tenta `c++2b` e
depois C++20, com diagnóstico de downgrade. Um padrão explicitamente escolhido
nunca é substituído. Opções que controlam a saída, a linguagem de entrada,
dependências e PCH são reservadas pelo launcher.

## PCH e semântica do fonte

PCH fica desativada por padrão. Use `--pch-default` para ativar o agregador
embutido, `--pch prefix.hpp` para um header personalizado, ou `pch = true` na
configuração (com `pch_header` opcional). `--no-pch` desativa mesmo quando a
configuração a habilita. `--pch-default` também substitui um header personalizado
da configuração pelo agregador embutido. `--rebuild-pch` habilita e reconstrói a
PCH e o executável; combinar com `--no-pch` é um erro.

A PCH é um **prefixo incluído antes do script**. Isso significa que uma macro
como `_GLIBCXX_DEBUG`, que configura um header pré-incluído, precisa ser uma
flag `-D` ou exigir `--no-pch`; defini-la depois no fonte não reconfigura a PCH.
Os headers do agregador também ficam implicitamente disponíveis. Para validar
que o programa declara todos os seus includes, compile com `--no-pch`.

GCC usa `.gch` com header sentinela para impedir fallback silencioso. Clang usa
`-include-pch`.

A validade de uma PCH é decidida pelo launcher, não pelo compilador. O manifest
da PCH registra todas as entradas do depfile (inclusive headers de sistema e
transitivos) com metadados em nanossegundos, alvo de symlink e SHA-256; no modo
de validação completa, também os diretórios de busca. As verificações dos
compiladores são só uma segunda barreira, e insuficientes isoladamente
(verificado com GCC 13/14 e Clang 18–23):

| Situação | GCC | Clang | Launcher |
|---|---|---|---|
| Conteúdo de header alterado | aceita a PCH obsoleta | rejeita se tamanho ou mtime (em segundos) mudou | MISS por metadados + hash |
| Mesmo tamanho e mesmo mtime | aceita | aceita | MISS (ctime/inode + hash) |
| Header transitivo removido | aceita | rejeita | MISS |
| `touch` com conteúdo idêntico | aceita | rejeitaria sem `-fpch-validate-input-files-content` | HIT, metadados atualizados |
| Novo header que sombreia outro | aceita | aceita | MISS no modo completo |

No Clang, `-fpch-validate-input-files-content` é usado na construção e no uso
quando a sonda de capacidades o aceita: um mtime diferente é resolvido pelo
conteúdo, e uma PCH com headers apenas tocados (checkout, restauração) continua
válida. Uma entrada alterada após ser lida durante a construção da PCH (mtime
ou ctime posterior ao início) impede a publicação: a compilação usa o prefixo
textual. Se o compilador rejeitar uma PCH que o launcher considerou válida, ela
é reconstruída no máximo uma vez por execução. As flags de compilação fazem parte da chave da PCH; flags de
exclusivamente de link não são aplicadas à sua construção. Opções de efeito
duplo, como `-pthread` em `LDLIBS`, também configuram a PCH. Flags de compilação
em categorias de link fora desse conjunto desativam o cache conservadoramente. Uma compilação com PCH que falha é
verificada com uma unidade mínima independente; só uma PCH rejeitada provoca
reconstrução e uma nova tentativa. Erros comuns do script não regeneram a PCH.

O fonte é copiado para um diretório privado contendo somente a unidade de
tradução; o shebang vira uma linha vazia. `#line` preserva nomes e números de
linha, e `-iquote` dá prioridade ao diretório do script sobre os diretórios de
busca explícitos. O cwd não muda. Usar stdin diretamente não preservava essa
prioridade nos compiladores testados. O stdin do programa nunca é consumido.

`__FILE__`, `__LINE__` e `std::source_location` são testados. Extensões que
observam o arquivo físico, como `__BASE_FILE__`, podem mostrar o temporário.
Nomes com espaços, aspas, Unicode e quebras de linha funcionam para o script;
headers com nomes que o próprio compilador/depfile não representa podem causar
diagnóstico ou desativação do cache. Nenhum desses nomes é executado pelo shell.

## Contrato do cache e concorrência

Local: `$XDG_CACHE_HOME/cxx_execute`, ou `~/.cache/cxx_execute`. Valores XDG
relativos são ignorados. Subdiretórios: `pch`, `binaries`, `metadata`,
`temporary` e `locks`. O diretório da ferramenta deve pertencer ao usuário,
ter modo 0700 e não ser um symlink. O cache não deve ser compartilhado entre
usuários ou máquinas. Ancestrais acessíveis por outros usuários também não
podem permitir escrita por grupo/outros, exceto diretórios com sticky bit
(como `/tmp`). Permissões inseguras produzem um erro, sem alteração silenciosa
das permissões existentes.

As chaves usam SHA-256 e serialização binária com comprimentos explícitos.
No modo padrão, um registro compacto associa o conteúdo do script e suas opções
ao executável publicado. O hit verifica apenas esse artefato local, preservando
as verificações de permissões, symlinks e integridade do binário; não carrega o
manifest de dependências externas nem exige que o compilador continue instalado.
Um cache antigo sem esse registro passa uma vez pelo lookup completo para criá-lo.

No modo `strict`, aplica-se a validação completa:
Metadados incluem dispositivo, inode, tamanho, permissões, mtime e ctime em
nanossegundos, caminho resolvido e hash. Arquivos inalterados não são relidos.
Um timestamp alterado com conteúdo igual permite atualizar os metadados sem
recompilar. O contrato pressupõe filesystem local com metadados confiáveis;
não cobre adulteração pelo mesmo usuário, restaurações que falsifiquem também
ctime/inode, ou modificações concorrentes após a última validação.

Em misses e recompilações, dependências de compilação usam `-MD`, incluindo
headers de sistema. As da PCH
são armazenadas separadamente e incorporadas à validade do binário. GNU ld e
lld fornecem depfiles com bibliotecas estáticas, objetos e scripts de link.
No modo de validação completa, symlinks e mudanças nos diretórios de busca
também são validados para detectar
arquivos novos que alterem a resolução. A varredura conservadora de diretórios
é limitada a 20000 entradas; ultrapassar o limite desativa a reutilização.

Wrappers, opções não classificadas, opções opacas de linker, plugins, response
files, headers fora dos diretórios de busca observados, consultas opacas
de existência de headers no código do usuário, macros temporais e depfiles
ambíguos executam sem reutilização persistente. O modo verbose informa a razão.
O filtro é conservador: pode desativar o cache por um token em um comentário.
Não há parser C++ próprio. Compiladores e bibliotecas padrão instalados são
considerados ferramentas confiáveis; arquivos ocultos lidos por extensões
arbitrárias não fazem parte do contrato suportado. Os diretórios de configuração
informados pelo Clang são observados: a presença de arquivos `.cfg` potencialmente
implícitos desativa a reutilização, assim como uma busca de configuração que
não possa ser inspecionada. `--config`, LTO e plugins também usam BYPASS.

Na compilação, os filtros conservadores de flags e conteúdo continuam aplicáveis
aos dois modos. A varredura recursiva dos diretórios de includes e a validação
dos diretórios de busca só ocorrem no modo `strict`,
inclusive na construção da PCH. Uma PCH reutilizada durante uma compilação
continua validando os arquivos de que depende para evitar usar headers obsoletos.

### Artefatos e store local

Cada produto de build é descrito por um `ArtifactKind` (PCH, interface de
módulo, header unit, objeto, executável, depfile, varredura de dependências,
resolução de pacotes) com identidade, toolchain, flags, entradas, artefatos
requeridos, política de validação e caminho publicado. A identidade é o
SHA-256 de tipo, identidade da toolchain, flags, chave das entradas e
identidades requeridas; o caminho separa por toolchain
(`objects/<toolchain>/<identidade>.o`). Hoje só PCH e executáveis são
produzidos, no cache global; os demais tipos já têm local e regras definidos
para builds de objetos e módulos.

Além do cache global, um workspace pode ter um store local `.cxxexecute/`
(`objects`, `modules`, `pch`, `deps`, `bin`, `metadata`, `temporary`, `locks`
e um `.gitignore` que ignora tudo). A raiz do workspace é o diretório do script,
ou `--workspace DIR` / `workspace = "dir"` na configuração do script; não há
busca em diretórios ancestrais. O store só é criado quando um artefato precisa
dele: scripts simples não deixam nada ao lado dos fontes, e o compilador
continua sendo executado no cwd do usuário, com saídas e depfiles no cache. O
store exige diretórios privados (0700) do usuário, recusa symlinks e
diretórios cujos ancestrais outros usuários possam alterar, publica por rename
atômico a partir de `temporary/`, usa locks por identidade, e só é removido se
for de fato um store e nenhuma publicação estiver em andamento. Diretórios
`.cxxexecute` nunca são observados como diretórios de busca, então publicações
não invalidam scripts. Opções de módulos do usuário (`-fmodule*`) continuam
desativando o cache e mantêm a semântica do compilador (por exemplo
`gcm.cache/` no cwd); o redirecionamento para `modules/` virá com o suporte a
módulos.

Locks por chave permitem scripts diferentes em paralelo. Compilações publicam
binários completos por rename atômico, seguidos de manifests atômicos. Entradas
incompletas ou alteradas são misses. Cache hits não carregam PCH nem iniciam
compiladores. Registros idênticos são deduplicados, e a resolução de ancestrais
é compartilhada dentro de cada validação, mantendo a verificação de symlinks. A execução é feita por descritor aberto, fechando os descritores
internos durante `exec`; argumentos, ambiente, cwd, umask, stdin/stdout/stderr
e sinais permanecem os do programa Linux.

A limpeza automática ocorre após compilações, por idade de publicação, sem
escritas de recência a cada hit. O limite é flexível enquanto artefatos estão
em uso. Locks não bloqueantes e `ETXTBSY` evitam remover executáveis ativos.
`cache clean` também respeita processos em andamento, remove metadados e limpa
temporários abandonados que possuem uma lease liberada. O limite contabiliza
artefatos, manifests e temporários; arquivos de lock são pequenos e estáveis.
Um SIGKILL entre criar o diretório temporário e criar sua lease pode deixar um
diretório órfão que exige remoção manual com os launchers parados. Locks não são
apagados, para não criar duas instâncias de lock para a mesma chave.

## Descoberta de dependências e pacotes

`scan` e `packages` inspecionam dependências **sem compilar nem executar** o
programa. A execução normal não depende deles: continua lendo os depfiles
escritos durante a compilação e nunca inicia um scanner.

```sh
cxx_execute scan app.cpp                       # texto
cxx_execute scan --format=json main.cpp a.cppm b.cppm
cxx_execute scan --format=dot --backend=clang *.cppm | dot -Tsvg > deps.svg
cxx_execute scan --resolve uses_libxml.cpp     # includes ausentes → pacotes
cxx_execute scan --package=openssl --static tls.cpp
cxx_execute packages find curl/curl.h SDL2/SDL.h
cxx_execute packages resolve --static libcurl zlib
cxx_execute packages refresh
```

Um script chamado `scan` ou `packages` continua executável com `--`
(`cxx_execute -- scan`). As opções `--format`, `--backend`, `--package`,
`--resolve`, `--static` e `--no-scan-cache` só valem para esses comandos.
O código de saída é 0 quando não há problemas, 1 quando há (dependência não
resolvida, varredura incompleta, problema no grafo de módulos ou resolução
ambígua) e 2 para uso incorreto.

### Modelo

Cada unidade produz um `DependencyScanResult`: arquivos com papel (fonte,
header local, header de sistema, recurso da toolchain, `-include`, `-imacros`,
PCH) e evidência (**observado** pelo compilador ou **inferido** pelo launcher),
módulos fornecidos e requeridos (nomeados, partições, header units), includes
ausentes e um status: `complete`, `partial` (há includes ausentes),
`inconclusive` (construções que um depfile não representa: `__has_include`,
`##`, `#embed`, macros temporais — a mesma política conservadora da execução),
`unsupported` ou `invalid`. Um depfile é o conjunto transitivo de arquivos
lidos, não as arestas entre includes, e o grafo não inventa essas arestas.

### Backends

| Backend | Quando | Como |
|---|---|---|
| `legacy` | padrão para unidades sem módulos | pré-processador real com `-M -MG`; `-MG` só identifica includes ausentes, e o resultado deixa de ser completo |
| `gcc` | GCC 14+ e unidades com `module`/`import` | `-fmodules-ts -fdeps-format=p1689r5` + depfile no mesmo processo |
| `clang` | Clang e unidades com módulos | `clang-scan-deps -format=p1689` da mesma versão (major.minor) do Clang selecionado, + depfile; várias unidades numa única compilation database |

`auto` escolhe `legacy` salvo quando a unidade declara ou importa módulos (um
teste léxico, nunca tomado como fato). Se o scanner falha, a unidade é
pré-processada e o resultado diz que as dependências de módulo são
desconhecidas. `-fmodules` nunca é usado no Clang. Limitações medidas no GCC 14:
não há `--compile-std-module` nem `-fmodules` (GCC 15), então `import std` não
tem provedor; `-fmodules-ts` define `__cpp_modules` (avisado quando um arquivo o
testa); uma PCH é rejeitada ou ignorada em unidades `-fmodules-ts`, e um prefixo
não pode preceder a declaração de módulo, por isso não é aplicado a unidades de
módulo. O GCC também trata como o mesmo arquivo dois headers `#pragma once` de
conteúdo e mtime idênticos e omite o segundo do depfile; a varredura avisa.

O grafo (`DependencyGraph`) usa apenas as unidades informadas, sem supor que o
nome do módulo é o nome do arquivo. Ele calcula a ordem dos provedores e aponta
ciclos de módulos (com o caminho), provedores ausentes ou duplicados, partições
importadas por outro módulo, includes não resolvidos, varreduras incompletas e
toolchains diferentes. Ciclos de include protegidos por guards não são
problemas.

Resultados completos ficam no store global (`DependencyScan`). A identidade
cobre o conteúdo do fonte, a toolchain, o backend e a versão do scanner, as
flags efetivas, a PCH, o cwd, o ambiente relevante e a versão do formato. A
validade cobre todos os arquivos lidos e os diretórios de busca, inclusive o de
cada unidade, de modo que um header novo que sombreie outro invalida o
resultado. Resultados parciais ou inconclusivos nunca são armazenados.

### Pacotes

1. **pkg-config/pkgconf** (`PKG_CONFIG` seleciona a implementação): versões,
   `--cflags` e `--libs` na ordem informada, com opções repetidas e opções de
   efeito duplo como `-pthread`; `--static` inclui `Requires.private` e
   `Libs.private`; a proveniência lista os `.pc` usados.
2. **Descoberta reversa** (header → pacote → módulo → flags). No Debian, Ubuntu
   e Mint usa as listas de arquivos do dpkg (respeitando `DPKG_ADMINDIR`). O
   módulo escolhido é aquele cujo `-I` cobre o diretório do header, sem supor
   que pacote, header e módulo tenham o mesmo nome. Um header no caminho padrão
   do compilador associa o único módulo do pacote. O resultado é `reliable`,
   `ambiguous` (vários módulos; escolha com `--package`) ou `inconclusive`
   (sem metadados; sugere só um `-I` de compilação, nunca flags de link).
   Interfaces RPM e Pacman existem e se declaram indisponíveis.
3. **Includes ausentes** (`scan --resolve`): resolve os headers que `-MG`
   reportou e repete a varredura com as novas flags até estabilizar. Para quando
   não há progresso, quando o conjunto ausente se repete ou após 4 rodadas.

Nada é instalado nem baixado, e nenhum script de configuração de terceiros é
executado. Headers da biblioteca padrão não geram bibliotecas. As resoluções
ficam no store (`PackageResolution`) e são invalidadas por `.pc`, diretórios do
`pc_path`, banco do dpkg e listas dos pacotes donos; `packages refresh` as
descarta.

As buscas reversas usam um índice SQLite em `<cache>/packages/`, carregado com
`dlopen("libsqlite3.so.0")` apenas por esses comandos (o launcher não liga
SQLite). Guarda só caminhos sob diretórios `include/` e é atualizado de forma
incremental. Enquanto o diretório `info/` e o arquivo `status` do dpkg não
mudam, nada mais é examinado; caso contrário, só as listas alteradas são
relidas, e `packages refresh` verifica todas. Sem libsqlite3, ou com
`CXX_EXECUTE_DPKG_INDEX=0`, as listas são lidas diretamente.
`CXX_EXECUTE_CLANG_BATCH=0` faz o Clang varrer uma unidade por processo. Os
números estão em [benchmarks/RESULTS.md](benchmarks/RESULTS.md).

## Métricas, testes e benchmarks

`--verbose` explica HIT/MISS/BYPASS. `--timings` mede configuração, identificação
do compilador, lookup, PCH, compilação + link, publicação e tempo do launcher
até `exec`. Tudo vai para stderr. Como o processo é substituído, não há medição
da duração do programa nem divisão fictícia entre compilação e link. O total
também inclui a captura prévia dos diretórios de busca e outros custos de
coordenação; as etapas exibidas não são uma decomposição exaustiva do total.

```bash
cxx_execute benchmarks/benchmark.cpp build/cxx_execute --profiles base
cxx_execute benchmarks/benchmark.cpp build/cxx_execute \
  --profiles O2,pipe,lld --scenarios no_pch,prepared_pch \
  --output benchmarks/flags-results.json
```

O CTest executa `tests/integration.cpp` com o launcher recém-compilado e um
cache dentro do diretório de build. Execute os scripts a partir da raiz do
repositório, usada também pelo CTest, para resolver os diretórios de include
de suas configurações. Eles também aceitam execução direta pelo shebang,
com `build/` no `PATH`:

```bash
./tests/integration.cpp build/cxx_execute
./benchmarks/profile_cache.cpp build/cxx_execute --samples 30 \
  --output /tmp/cxx-profile-direct
```

O perfil de cache requer `strace` e `gzip`; execute-o no NativeLab quando o
ambiente restringir `ptrace`. O teste de integração de tracing informa SKIP
quando `strace` ou `ptrace` não estão disponíveis. As configurações adjacentes
dos scripts ativam a validação dos headers compartilhados em `tools/` e
`benchmarks/`, para que mudanças nesses helpers invalidem o cache dos scripts.

O harness usa três aquecimentos e vinte amostras por padrão. Mede até o primeiro
marcador de `main` por pipe privado, incluindo escalonamento do sistema, e salva
amostras, mediana, p95, versões, comandos e tamanhos em JSON. O cenário `cold`
limpa somente o cache da ferramenta; não limpa o page cache do Linux. Executar benchmarks
sem builds/testes concorrentes. Não se presume que PCH, `-pipe` ou lld sejam
sempre mais rápidos. Veja os [resultados locais medidos](benchmarks/RESULTS.md),
com dados brutos por cenário. Na medição original com validação externa, o cache
hit ficou perto de 30 ms; a PCH ampla foi mais lenta que compilar sem PCH.
O hit direto e a PCH desativada são agora os padrões. Os benchmarks que comparam
PCH habilitam `--pch-default` explicitamente. Na comparação atual com o mesmo
launcher, o hit direto ficou perto de 2 ms até `main`, contra 29–31 ms com
validação externa. Veja os dados e as condições em benchmarks/RESULTS.md.

A suíte usa GCC/Clang reais, cache e configuração isolados. Inclui invalidação,
PCH, concorrência, stdin, argumentos, sinais, caminhos especiais, bibliotecas,
configuração inválida e artefatos corrompidos. Quando disponível, strace verifica
que cache hit não inicia compilador. Testes não disponíveis são explicitamente
marcados, sem simular resultados.

O CTest também executa `scan_tests` (P1689 nas grafias do GCC e do Clang,
papéis do depfile, problemas do grafo, registros e JSON) e
`tests/scan_integration.cpp`. Este último cobre includes convencionais,
invalidação, PCH, `#embed`, módulos e seus problemas, pacotes locais
determinísticos (um `PKG_CONFIG_PATH` e um banco dpkg privados, com bibliotecas
estática e dinâmica construídas no teste) e as bibliotecas instaladas (libcurl,
SQLite, zlib, libxml2, OpenSSL, fmt, nlohmann/json e GLM; ausentes viram SKIP
com o motivo). Com `GLM_INCLUDE_DIR` apontando para uma árvore de fontes do GLM
(o diretório que contém `glm/glm.hpp`), um caso testa essa cópia como pacote
header-only. Sem `.pc`, nenhum pacote a possui e a resolução não adivinha; com
um `.pc` privado, a resolução é confiável, sem flags de link. Como
`detail/setup.hpp` usa `##`, a política conservadora torna a varredura
inconclusiva e a execução não é armazenada em cache. `benchmarks/scan_benchmark.cpp` mede varreduras e resoluções.

A validação local anterior passou nos testes unitários e em 25 testes de integração
sem skips, incluindo strace via NativeLab. Builds GCC/Clang, testes unitários com
ASan/UBSan e instalação também foram verificados. O `clang-format` passou com a
configuração do repositório. O `clang-tidy` foi executado; ainda há avisos de
estilo e interoperabilidade com APIs POSIX a tratar. O registro está em
[tests/validation.json](tests/validation.json).

## Organização e limites

`src/config.cpp` trata CLI/configuração; `compiler.cpp` identifica toolchains e
classifica flags; `pch.cpp` implementa os dois backends; `dependency.cpp` lê
depfiles e manifests; `cache.cpp` cuida de armazenamento/limpeza; `process.cpp`
isola subprocessos e execução; `runner.cpp` coordena o fluxo. `util.cpp` reúne
hash, serialização, arquivos e locks. `scan.cpp` (backends), `graph.cpp`,
`scan_cli.cpp`, `packages.cpp`, `dpkg_index.cpp` e `json.cpp` implementam a
descoberta de dependências e pacotes.

A execução suporta uma unidade de tradução principal. Módulos são descobertos
e ordenados por `scan`, mas ainda não compilados pela execução, e pacotes
resolvidos não são aplicados automaticamente a ela. Não implementa REPL,
daemon, cache remoto ou outros sistemas operacionais. Uma PCH grande
pode custar mais que uma compilação simples; a prioridade é cache hit correto.
Perfis de headers menores e redução dos custos de validação são próximos passos
a avaliar com os benchmarks, preservando o contrato de validade.
