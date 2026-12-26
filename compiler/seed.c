// Stage zero accepts only the trusted bootstrap subset in compiler.ins.
// It never processes user programs. Each operand is evaluated into a GC slot.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>

static FILE *in;
static char tok[8192], functions[512][128], locals[512][128];
static int line, count, slots, locals_n, ids[512], pass;

static void bad(const char *expected) {
    fprintf(stderr, "seed line %d: expected %s, saw '%s'\n", line, expected, tok);
    exit(1);
}
static int peek(void) {
    int c = fgetc(in);
    if (c != EOF)
        ungetc(c, in);
    return c;
}
static void next(void) {
    int c, n = 0;
    do {
        c = fgetc(in);
        if (c == '/' && peek() == '/') {
            while (c != '\n' && c != EOF)
                c = fgetc(in);
        }
        if (c == '\n')
            line++;
    } while (isspace(c));
    if (c == EOF) {
        tok[0] = 0;
        return;
    }
    tok[n++] = c;
    if (c == '"') {
        do {
            if (n > 8188 || (c = fgetc(in)) == EOF || c == '\n')
                bad("short string");
            tok[n++] = c;
            if (c == '\\')
                tok[n++] = fgetc(in);
        } while (c != '"');
    } else if (isalnum(c) || c == '_') {
        while (isalnum(peek()) || peek() == '_') {
            if (n == 127)
                bad("short name");
            tok[n++] = fgetc(in);
        }
    } else if ((strchr("!=<>", c) && peek() == '=') || (c == '-' && peek() == '>') ||
               ((c == '|' || c == '&' || c == '*') && peek() == c))
        tok[n++] = fgetc(in);
    tok[n] = 0;
}
static int eat(const char *s) {
    if (strcmp(s, tok))
        return 0;
    next();
    return 1;
}
static void need(const char *s) {
    if (!eat(s))
        bad(s);
}
static void take_name(char *p) {
    if (strlen(tok) > 127 || !isalpha((unsigned char)*tok))
        bad("identifier");
    strcpy(p, tok);
    next();
}
static void out(const char *fmt, ...) {
    if (!pass)
        return;
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}
static int slot(void) {
    if (slots >= 2048)
        bad("smaller function");
    return slots++;
}
static int bind(const char *s) {
    if (locals_n >= 512)
        bad("fewer locals");
    strcpy(locals[locals_n], s);
    return ids[locals_n++] = slot();
}
static int get(const char *s) {
    for (int i = locals_n - 1; i >= 0; i--)
        if (!strcmp(s, locals[i]))
            return ids[i];
    fprintf(stderr, "undefined seed binding %s\n", s);
    bad("local");
    return 0;
}
static int prec(void) {
    if (!strcmp(tok, "||"))
        return 1;
    if (!strcmp(tok, "&&"))
        return 2;
    if (!strcmp(tok, "==") || !strcmp(tok, "!="))
        return 3;
    if (*tok == '<' || *tok == '>')
        return 4;
    if (*tok == '+' || *tok == '-')
        return 5;
    if (!strcmp(tok, "**"))
        return 7;
    if (*tok == '*' || *tok == '/' || *tok == '%')
        return 6;
    return 0;
}
static int expr(int);
static int call(const char *name, int tmp) {
    int args[64], n = 0, fn = 0;
    if (!eat(")")) {
        do {
            if (n == 64)
                bad("fewer arguments");
            args[n++] = expr(1);
        } while (eat(","));
        need(")");
    }
    for (int i = 0; i < count; i++)
        if (!strcmp(functions[i], name))
            fn = 1;
    if (fn)
        out("v[%d]=L_%s(NULL,", tmp, name);
    else
        out("v[%d]=B_%s(", tmp, name);
    if (fn)
        out(n ? "(V[]){" : "NULL");
    for (int i = 0; i < n; i++)
        out("%sv[%d]", i ? "," : "", args[i]);
    out(fn && n ? "});\n" : ");\n");
    return tmp;
}
static int atom(void) {
    int t = slot();
    if (eat("(")) {
        if (eat(")")) {
            out("v[%d]=VUNIT;\n", t);
            return t;
        }
        int a = expr(1);
        need(")");
        return a;
    }
    if (*tok == '!' || *tok == '-') {
        char op = *tok;
        next();
        int a = atom();
        out("v[%d]=op(\"%c\",v[%d],VUNIT);\n", t, op, a);
        return t;
    }
    if (tok[0] == '"')
        out("v[%d]=vs(%s);\n", t, tok);
    else if (isdigit((unsigned char)*tok))
        out("v[%d]=vi(%s);\n", t, tok);
    else if (!strcmp(tok, "true") || !strcmp(tok, "false"))
        out("v[%d]=vb(%s);\n", t, tok);
    else {
        char name[128];
        take_name(name);
        if (eat("("))
            return call(name, t);
        return get(name);
    }
    next();
    return t;
}
static int more(int a, int min) {
    while (prec() >= min) {
        int p = prec(), t = slot();
        char op[4];
        if (strlen(tok) > 2)
            bad("operator");
        strcpy(op, tok);
        next();
        if (p < 3)
            out("v[%d]=v[%d]; if(%sv[%d].i){\n", t, a, p == 1 ? "!" : "", a);
        int b = expr(p + (strcmp(op, "**") != 0));
        if (p < 3)
            out("v[%d]=v[%d];}\n", t, b);
        else
            out("v[%d]=op(\"%s\",v[%d],v[%d]);\n", t, op, a, b);
        a = t;
    }
    return a;
}
static int expr(int min) { return more(atom(), min); }
static void block(void) {
    need("{");
    int before = locals_n;
    while (!eat("}")) {
        if (eat("let") || eat("var")) {
            char s[128];
            take_name(s);
            need("=");
            int a = expr(1);
            int b = bind(s);
            out("v[%d]=v[%d];\n", b, a);
            need(";");
        } else if (eat("if")) {
            int a = expr(1);
            out("if(v[%d].i){\n", a);
            block();
            out("}\n");
            if (eat("else")) {
                out("else{\n");
                block();
                out("}\n");
            }
            need(";");
        } else if (eat("while")) {
            out("for(;;){lm_poll();\n");
            int a = expr(1);
            out("if(!v[%d].i)break;\n", a);
            block();
            out("}\n");
            need(";");
        } else if (eat("return")) {
            int a = expr(1);
            out("return lm_return(&fr,v[%d]);\n", a);
            need(";");
        } else {
            int a = atom();
            if (eat("=")) {
                int b = expr(1);
                out("v[%d]=v[%d];\n", a, b);
            } else
                more(a, 1);
            need(";");
        }
    }
    locals_n = before;
}
static int lengths[512];
static void function(int i) {
    need("fn");
    char name[128];
    take_name(name);
    need("(");
    locals_n = slots = 0;
    if (!pass) {
        strcpy(functions[i], name);
        printf("V L_%s(V*,V*);\n", name);
    }
    out("V L_%s(V *env,V *a){(void)env;(void)a; V v[%d]={0}; LmFrame "
        "fr={lm_top,v,%d};lm_top=&fr;\n",
        name, lengths[i] + 1, lengths[i]);
    if (!eat(")")) {
        do {
            char s[128];
            take_name(s);
            need(":");
            next();
            int j = bind(s);
            out("v[%d]=a[%d];\n", j, j);
        } while (eat(","));
        need(")");
    }
    need("->");
    next();
    out("lm_poll();\n");
    block();
    out("return lm_return(&fr,VUNIT);}\n");
    lengths[i] = slots;
}
int main(int argc, char **argv) {
    if (argc != 2 || !(in = fopen(argv[1], "r")))
        return 1;
    puts("#include \"value.h\"");
    for (pass = 0; pass < 2; pass++) {
        rewind(in);
        line = 1;
        next();
        int i = 0;
        while (*tok) {
            if (i >= 512)
                bad("fewer functions");
            function(i++);
        }
        count = i;
    }
    fclose(in);
    return ferror(stdout) != 0;
}
