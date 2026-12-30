use std::collections::BTreeMap;

use proc_macro2::{Delimiter, Group, TokenStream, TokenTree};
use syn::parse::{Parse, ParseStream};
use syn::punctuated::Punctuated;
use syn::{Attribute, Expr, Ident, Meta, Pat, Token, Type};

use crate::ast::*;

#[derive(Debug, Clone)]
pub struct CfgTarget {
    pub os: String,
    pub arch: String,
    pub include_tests: bool,
}

impl CfgTarget {
    pub fn host(include_tests: bool) -> Self {
        Self {
            os: std::env::consts::OS.to_string(),
            arch: std::env::consts::ARCH.to_string(),
            include_tests,
        }
    }

    pub fn new(os: String, arch: String, include_tests: bool) -> Self {
        Self { os, arch, include_tests }
    }

    fn vendor(&self) -> &str {
        match self.os.as_str() {
            "macos" | "ios" | "tvos" | "watchos" | "visionos" => "apple",
            "windows" => "pc",
            _ => "unknown",
        }
    }

    fn is_unix(&self) -> bool {
        self.os != "windows" && self.os != "wasm32" && self.os != "unknown"
    }

    fn is_windows(&self) -> bool {
        self.os == "windows"
    }
}

pub fn eval_cfg_meta(meta: &Meta, target: &CfgTarget) -> Option<bool> {
    match meta {
        Meta::Path(p) => {
            let id = p.get_ident()?.to_string();
            match id.as_str() {
                "unix" => Some(target.is_unix()),
                "windows" => Some(target.is_windows()),
                "test" => Some(target.include_tests),
                "debug_assertions" => Some(true),
                _ => None,
            }
        }
        Meta::NameValue(nv) => {
            let key = nv.path.get_ident()?.to_string();
            let val = match &nv.value {
                Expr::Lit(el) => match &el.lit {
                    syn::Lit::Str(ls) => ls.value(),
                    _ => return None,
                },
                _ => return None,
            };
            match key.as_str() {
                "target_os" => Some(target.os == val),
                "target_arch" => Some(target.arch == val),
                "target_vendor" => Some(target.vendor() == val),
                "target_family" => {
                    if val == "unix" {
                        Some(target.is_unix())
                    } else if val == "windows" {
                        Some(target.is_windows())
                    } else {
                        Some(false)
                    }
                }
                _ => None,
            }
        }
        Meta::List(ml) => {
            let op = ml.path.get_ident()?.to_string();
            let nested = ml
                .parse_args_with(Punctuated::<Meta, Token![,]>::parse_terminated)
                .ok()?;
            match op.as_str() {
                "not" => {
                    let inner = nested.first()?;
                    eval_cfg_meta(inner, target).map(|b| !b)
                }
                "all" => {
                    let mut all_known = true;
                    for item in &nested {
                        match eval_cfg_meta(item, target) {
                            Some(false) => return Some(false),
                            Some(true) => {}
                            None => all_known = false,
                        }
                    }
                    if all_known { Some(true) } else { None }
                }
                "any" => {
                    let mut all_known = true;
                    for item in &nested {
                        match eval_cfg_meta(item, target) {
                            Some(true) => return Some(true),
                            Some(false) => {}
                            None => all_known = false,
                        }
                    }
                    if all_known { Some(false) } else { None }
                }
                _ => None,
            }
        }
    }
}

pub fn eval_cfg_tokens(tokens: &TokenStream, target: &CfgTarget) -> Option<bool> {
    let meta: Meta = syn::parse2(tokens.clone()).ok()?;
    eval_cfg_meta(&meta, target)
}

pub fn is_cfg_active(attrs: &[Attribute], target: &CfgTarget) -> bool {
    for attr in attrs {
        if !attr.path().is_ident("cfg") {
            continue;
        }
        if let Meta::List(ml) = &attr.meta {
            if eval_cfg_tokens(&ml.tokens, target) == Some(false) {
                return false;
            }
        }
    }
    true
}

#[derive(Debug, Clone)]
pub struct SimpleMacroRule {
    pub params: Vec<(String, String)>, // (name, frag_kind)
    pub body: TokenStream,
}

fn parse_simple_macro_params(input: ParseStream) -> syn::Result<Vec<(String, String)>> {
    let mut params = Vec::new();
    while !input.is_empty() {
        let _: Token![$] = input.parse()?;
        let name: Ident = input.parse()?;
        let _: Token![:] = input.parse()?;
        let frag: Ident = input.parse()?;
        let fk = frag.to_string();
        if !matches!(fk.as_str(), "ident" | "ty" | "expr" | "literal" | "path") {
            return Err(syn::Error::new(frag.span(), "unsupported frag"));
        }
        params.push((name.to_string(), fk));
        if input.peek(Token![,]) {
            let _: Token![,] = input.parse()?;
        } else {
            break;
        }
    }
    Ok(params)
}

pub fn extract_simple_macro_rule(mac: &syn::Macro) -> Option<SimpleMacroRule> {
    mac.parse_body_with(|input: ParseStream| {
        let pat_group;
        syn::parenthesized!(pat_group in input);
        let params = parse_simple_macro_params(&pat_group)?;
        let _: Token![=>] = input.parse()?;
        let body: TokenStream = if input.peek(syn::token::Brace) {
            let inner;
            syn::braced!(inner in input);
            inner.parse()?
        } else if input.peek(syn::token::Paren) {
            let inner;
            syn::parenthesized!(inner in input);
            inner.parse()?
        } else {
            return Err(input.error("expected braced body"));
        };
        let _ = input.parse::<Option<Token![;]>>();
        if !input.is_empty() {
            return Err(input.error("multiple macro arms"));
        }
        Ok(SimpleMacroRule { params, body })
    })
    .ok()
}

fn substitute_macro_tokens(body: TokenStream, bindings: &BTreeMap<String, TokenStream>) -> TokenStream {
    let mut out = TokenStream::new();
    let mut iter = body.into_iter().peekable();
    while let Some(tt) = iter.next() {
        match tt {
            TokenTree::Punct(p) if p.as_char() == '$' => {
                if let Some(TokenTree::Ident(id)) = iter.peek() {
                    let key = id.to_string();
                    if let Some(rep) = bindings.get(&key) {
                        iter.next();
                        out.extend(rep.clone());
                        continue;
                    }
                }
                out.extend(std::iter::once(TokenTree::Punct(p)));
            }
            TokenTree::Group(g) => {
                let sub = substitute_macro_tokens(g.stream(), bindings);
                let mut ng = Group::new(g.delimiter(), sub);
                ng.set_span(g.span());
                out.extend(std::iter::once(TokenTree::Group(ng)));
            }
            other => out.extend(std::iter::once(other)),
        }
    }
    out
}

pub fn expand_simple_macro_items(rule: &SimpleMacroRule, call: &syn::Macro) -> Option<syn::File> {
    let bindings = call
        .parse_body_with(|input: ParseStream| {
            let mut map = BTreeMap::new();
            for (idx, (pname, fk)) in rule.params.iter().enumerate() {
                if idx > 0 {
                    let _: Token![,] = input.parse()?;
                }
                let ts = match fk.as_str() {
                    "ident" => {
                        let v: Ident = input.parse()?;
                        quote::quote!(#v)
                    }
                    "ty" => {
                        let v: Type = input.parse()?;
                        quote::quote!(#v)
                    }
                    "expr" => {
                        let v: Expr = input.parse()?;
                        quote::quote!(#v)
                    }
                    "literal" => {
                        let v: syn::Lit = input.parse()?;
                        quote::quote!(#v)
                    }
                    "path" => {
                        let v: syn::Path = input.parse()?;
                        quote::quote!(#v)
                    }
                    _ => return Err(input.error("bad frag")),
                };
                map.insert(pname.clone(), ts);
            }
            let _ = input.parse::<Option<Token![,]>>();
            Ok(map)
        })
        .ok()?;
    let expanded = substitute_macro_tokens(rule.body.clone(), &bindings);
    syn::parse2::<syn::File>(expanded).ok()
}

pub struct SelectBranch {
    pub pat: Pat,
    pub future: Expr,
    pub guard: Option<Expr>,
    pub body: Expr,
}

fn parse_expr_until_select_delim(input: ParseStream) -> syn::Result<Expr> {
    let mut ts = TokenStream::new();
    while !input.is_empty() && !input.peek(Token![,]) && !input.peek(Token![=>]) {
        let tt: TokenTree = input.parse()?;
        ts.extend(std::iter::once(tt));
    }
    syn::parse2(ts)
}

pub fn parse_select_branches(mac: &syn::Macro) -> Option<(bool, Vec<SelectBranch>)> {
    mac.parse_body_with(|input: ParseStream| {
        let mut biased = false;
        if input.peek(Ident) {
            let fork = input.fork();
            let kw: Ident = fork.parse()?;
            if kw == "biased" && fork.peek(Token![;]) {
                let _: Ident = input.parse()?;
                let _: Token![;] = input.parse()?;
                biased = true;
            }
        }
        let mut branches = Vec::new();
        while !input.is_empty() {
            let pat = Pat::parse_multi_with_leading_vert(input)?;
            let _: Token![=] = input.parse()?;
            let future = parse_expr_until_select_delim(input)?;
            let guard = if input.peek(Token![,]) {
                let fork = input.fork();
                let _: Token![,] = fork.parse()?;
                if fork.peek(Token![if]) {
                    let _: Token![,] = input.parse()?;
                    let _: Token![if] = input.parse()?;
                    Some(parse_expr_until_select_delim(input)?)
                } else {
                    None
                }
            } else {
                None
            };
            let _: Token![=>] = input.parse()?;
            let body: Expr = if input.peek(syn::token::Brace) {
                let block: syn::Block = input.parse()?;
                Expr::Block(syn::ExprBlock {
                    attrs: Vec::new(),
                    label: None,
                    block,
                })
            } else {
                let mut ts = TokenStream::new();
                while !input.is_empty() && !input.peek(Token![,]) {
                    let tt: TokenTree = input.parse()?;
                    ts.extend(std::iter::once(tt));
                }
                syn::parse2(ts)?
            };
            let _ = input.parse::<Option<Token![,]>>();
            branches.push(SelectBranch { pat, future, guard, body });
        }
        Ok((biased, branches))
    })
    .ok()
}

pub struct DefineSliceSpec {
    pub vis: syn::Visibility,
    pub name: Ident,
    pub value_ty: Type,
    pub resource: Expr,
    pub tier: Expr,
    pub policy: Expr,
    pub byte_size_param: Ident,
    pub byte_size_body: Expr,
    pub same_value: Option<(Ident, Ident, Expr)>,
}

impl Parse for DefineSliceSpec {
    fn parse(input: ParseStream) -> syn::Result<Self> {
        let _attrs = input.call(Attribute::parse_outer)?;
        let vis: syn::Visibility = input.parse()?;
        let _: Token![struct] = input.parse()?;
        let name: Ident = input.parse()?;
        let inner;
        syn::braced!(inner in input);
        let mut value_ty = None;
        let mut resource = None;
        let mut tier = None;
        let mut policy = None;
        let mut byte_size = None;
        let mut same_value = None;
        while !inner.is_empty() {
            let key: Ident = inner.parse()?;
            let _: Token![:] = inner.parse()?;
            match key.to_string().as_str() {
                "value" => value_ty = Some(inner.parse::<Type>()?),
                "resource" => resource = Some(inner.parse::<Expr>()?),
                "tier" => tier = Some(inner.parse::<Expr>()?),
                "policy" => policy = Some(inner.parse::<Expr>()?),
                "byte_size" => {
                    let _: Token![|] = inner.parse()?;
                    let p: Ident = inner.parse()?;
                    let _: Token![|] = inner.parse()?;
                    let b: Expr = inner.parse()?;
                    byte_size = Some((p, b));
                }
                "same_value" => {
                    let _: Token![|] = inner.parse()?;
                    let a: Ident = inner.parse()?;
                    let _: Token![,] = inner.parse()?;
                    let b: Ident = inner.parse()?;
                    let _: Token![|] = inner.parse()?;
                    let body: Expr = inner.parse()?;
                    same_value = Some((a, b, body));
                }
                _ => return Err(syn::Error::new(key.span(), "unexpected field in define_slice!")),
            }
            let _ = inner.parse::<Option<Token![,]>>();
        }
        let (byte_size_param, byte_size_body) =
            byte_size.ok_or_else(|| input.error("missing byte_size"))?;
        Ok(DefineSliceSpec {
            vis,
            name,
            value_ty: value_ty.ok_or_else(|| input.error("missing value"))?,
            resource: resource.ok_or_else(|| input.error("missing resource"))?,
            tier: tier.ok_or_else(|| input.error("missing tier"))?,
            policy: policy.ok_or_else(|| input.error("missing policy"))?,
            byte_size_param,
            byte_size_body,
            same_value,
        })
    }
}

pub fn expand_define_slice_items(mac: &syn::Macro) -> Option<syn::File> {
    let spec: DefineSliceSpec = mac.parse_body().ok()?;
    let DefineSliceSpec {
        vis,
        name,
        value_ty,
        resource,
        tier,
        policy,
        byte_size_param,
        byte_size_body,
        same_value,
    } = spec;
    let same_fn = if let Some((a, b, body)) = same_value {
        quote::quote! {
            fn same_value(#a: &Self::Value, #b: &Self::Value) -> bool { #body }
        }
    } else {
        quote::quote! {}
    };
    let ts = quote::quote! {
        #vis struct #name;
        impl Slice for #name {
            type Value = #value_ty;
            fn resource() -> ResourceKind { #resource }
            fn tier() -> Tier { #tier }
            fn policy() -> SlicePolicy { #policy }
            fn byte_size(#byte_size_param: &Self::Value) -> usize { #byte_size_body }
            #same_fn
        }
    };
    syn::parse2::<syn::File>(ts).ok()
}

#[allow(dead_code)]
fn _keep_delimiter_import(_: Delimiter) -> Option<MatchArmAst> {
    None
}
