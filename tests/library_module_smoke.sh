#!/usr/bin/env bash
# Run through run-isolated.sh so publication and consumer builds use a private
# registry and workspace. Every library in this suite is required.
set -euo pipefail

launcher=$1
generator=$2
compiler=$3

publish() {
    local package=$1 module=$2
    shift 2
    pkg-config --modversion "$package"
    "$generator" --compiler="$compiler" --validate="$compiler" \
        --package="$package" --module="$module" --name="$module" --publish "$@"
}

run_consumer() {
    local source=$1
    shift
    "$launcher" --compiler "$compiler" --modules=on "$@" "$source"
}

publish opencv4 opencv4 --macros=constants,types --emit-macro-header
publish lept leptonica --header=allheaders.h --gcc14-unnamed-enums
publish libxml-2.0 xml2
publish tesseract tesseract
publish openssl openssl --exclude-header=openssl/asn1_mac.h
pango_header=
read -r -a pango_flags <<< "$(pkg-config --cflags-only-I pangocairo)"
for flag in "${pango_flags[@]}"; do
    candidate="${flag#-I}/pango/pangocairo.h"
    if [[ -f "$candidate" ]]; then
        pango_header=$candidate
        break
    fi
done
: "${pango_header:?Could not find pango/pangocairo.h on the pkg-config include path}"
publish pangocairo pangocairo --header="$pango_header"
publish icu-uc icu_uc --header=unicode/ustring.h
publish icu-i18n icu_i18n --header=unicode/ucol.h

# Read ICU's configured C symbol names, which may have a version suffix.
icu_symbol() {
    local header=$1 symbol=$2
    local -a flags
    read -r -a flags <<< "$(pkg-config --cflags icu-uc)"
    printf '#include <%s>\n%s\n' "$header" "$symbol" |
        "$compiler" "${flags[@]}" -E -P -x c++ - | tail -n 1
}
strlen_symbol=$(icu_symbol unicode/ustring.h u_strlen)
collator_open=$(icu_symbol unicode/ucol.h ucol_open)
collator_close=$(icu_symbol unicode/ucol.h ucol_close)

cat > modules.cpp <<EOF
import leptonica;
import xml2;
import tesseract;
import openssl;
import icu_uc;
import icu_i18n;

int main() {
    auto *pix = pixCreate(3, 2, 8);
    if (!pix || pixGetWidth(pix) != 3) return 1;
    pixDestroy(&pix);
    auto *doc = xmlReadMemory("<root/>", 7, "memory.xml", nullptr, XML_PARSE_NONET);
    if (!doc) return 2;
    xmlFreeDoc(doc);
    if (!TessVersion()[0]) return 3;
    auto *tls = SSL_CTX_new(TLS_method());
    if (!tls) return 4;
    SSL_CTX_free(tls);
    const UChar word[] = {u'a', u'b', 0};
    if ($strlen_symbol(word) != 2) return 5;
    UErrorCode status = U_ZERO_ERROR;
    auto *collator = $collator_open("root", &status);
    if (!collator || status > U_ZERO_ERROR) return 6;
    $collator_close(collator);
}
EOF
run_consumer modules.cpp

# The train_v3 dependency mix with the same module/header boundaries.
cat > rendering.cpp <<'EOF'
#include <cairo.h>
#include <glib-object.h>

import opencv4;
import pangocairo;

int main() {
    cv::Mat1f a(1, 1, 2.f), b(1, 1, 3.f);
    cv::Mat1f sum = a + b;
    a += b + b;
    a -= 2.;
    if (sum(0) != 5 || a(0) != 6 || cvRound(3.6) != 4 ||
        CV_VERSION_MAJOR != 4) return 1;

    auto *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 16, 16);
    auto *context = cairo_create(surface);
    auto *layout = pango_cairo_create_layout(context);
    auto *text = g_utf8_normalize("a", -1, G_NORMALIZE_NFC);
    if (!layout || !text) return 2;
    pango_layout_set_text(layout, text, -1);
    pango_cairo_show_layout(context, layout);
    g_free(text);
    g_object_unref(layout);
    const auto status = cairo_status(context);
    cairo_destroy(context);
    cairo_surface_destroy(surface);
    return status != CAIRO_STATUS_SUCCESS;
}
EOF
run_consumer rendering.cpp --package=cairo --package=gobject-2.0

cat > tiff.cpp <<'EOF'
#include <tiffio.h>
int main() { return TIFFGetVersion() ? 0 : 1; }
EOF
"$launcher" --compiler "$compiler" --auto-link --verbose tiff.cpp 2>&1 |
    tee tiff.log
grep -F 'Auto-link: libtiff-4' tiff.log

publish opencv4 opencv4 --disable-wrap-static
cat > opencv_mixed.cpp <<'EOF'
#include <opencv2/core.hpp>
import opencv4;

int main() {
    cv::Mat1f a(1, 1, 2.f), b(1, 1, 3.f);
    cv::Mat1f sum = a + b;
    a += b + b;
    return sum(0) != 5 || a(0) != 8;
}
EOF
run_consumer opencv_mixed.cpp --package=opencv4
