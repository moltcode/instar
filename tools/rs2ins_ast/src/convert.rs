use quote::ToTokens;
use syn::punctuated::Punctuated;
use syn::{
    Attribute, Block, Expr, ExprLit, Fields, FnArg, ForeignItem, GenericArgument, GenericParam,
    Generics, ImplItem, Item, Lit, Meta, Pat, PathArguments, ReturnType, Stmt, Token, TraitItem,
    Type, TypeParamBound, Visibility,
};

use std::collections::BTreeMap;

use crate::ast::*;
use crate::macros::{
    CfgTarget, SimpleMacroRule, eval_cfg_tokens, expand_define_slice_items,
    expand_simple_macro_items, extract_simple_macro_rule, is_cfg_active, parse_select_branches,
};

pub struct Converter {
    pub include_tests: bool,
    pub target: CfgTarget,
    pub local_macros: BTreeMap<String, SimpleMacroRule>,
    pub markers: ModuleMarkers,
    pub skipped_cfg_test: usize,
    pub macro_calls: usize,
}

impl Converter {
    #[allow(dead_code)]
    pub fn new(include_tests: bool) -> Self {
        Self::with_target(CfgTarget::host(include_tests))
    }

    pub fn with_target(target: CfgTarget) -> Self {
        Self {
            include_tests: target.include_tests,
            target,
            local_macros: BTreeMap::new(),
            markers: ModuleMarkers::default(),
            skipped_cfg_test: 0,
            macro_calls: 0,
        }
    }

    pub fn convert_file(&mut self, path: String, file_path: String, is_mod_rs: bool, file: &syn::File) -> ModuleAst {
        let mut docs = Vec::new();
        let mut attrs = Vec::new();
        for attr in &file.attrs {
            if let Some(d) = doc_line(attr) {
                docs.push(d);
            } else {
                attrs.push(convert_attr(attr, true));
            }
        }
        let mut uses = Vec::new();
        let mut submods = Vec::new();
        let mut items = Vec::new();
        for item in &file.items {
            if let Item::Use(u) = item {
                let tree = compact_tokens(&u.tree, 300);
                if tree.contains("gpui") {
                    self.markers.has_gpui = true;
                }
                if tree.contains("tokio") {
                    self.markers.has_tokio = true;
                }
                if tree.contains("serde") {
                    self.markers.has_serde = true;
                }
                if tree.contains("RefCell") {
                    self.markers.has_refcell = true;
                }
                if tree.contains("::rc::") || tree.contains("Rc") {
                    self.markers.has_rc = true;
                }
                if tree.contains("Arc") {
                    self.markers.has_arc = true;
                }
                if tree.contains("Mutex") || tree.contains("RwLock") {
                    self.markers.has_mutex = true;
                }
                let mut entries = Vec::new();
                flatten_use_tree(Vec::new(), &u.tree, &mut entries);
                uses.push(UseAst {
                    vis: vis_str(&u.vis),
                    is_glob: tree.ends_with("::*") || entries.iter().any(|e| e.is_glob),
                    tree,
                    entries,
                });
            }
            if let Item::Mod(m) = item {
                if m.content.is_none() && !is_cfg_test(&m.attrs) && is_cfg_active(&m.attrs, &self.target) {
                    submods.push(m.ident.to_string());
                }
            }
            if let Some(converted) = self.convert_item(item) {
                items.push(converted);
            }
        }
        ModuleAst {
            path,
            file: file_path,
            is_mod_rs,
            docs,
            attrs,
            uses,
            submods,
            items,
            markers: self.markers.clone(),
            parse_error: None,
        }
    }

    pub fn convert_item(&mut self, item: &Item) -> Option<ItemAst> {
        let attrs_opt = item_attrs(item);
        let cfg_test = attrs_opt.map(is_cfg_test).unwrap_or(false);
        if cfg_test {
            self.markers.has_cfg_test = true;
            if !self.include_tests {
                self.skipped_cfg_test += 1;
                return None;
            }
        }
        if let Some(attrs) = attrs_opt {
            if !is_cfg_active(attrs, &self.target) {
                return None;
            }
        }
        Some(match item {
            Item::Struct(s) => {
                let derives = extract_derives(&s.attrs);
                let serde = extract_serde(&s.attrs, &derives);
                if serde.is_some() {
                    self.markers.has_serde = true;
                }
                let generics = self.convert_generics(&s.generics);
                let (fields_kind, fields) = self.convert_fields(&s.fields);
                ItemAst::Struct {
                    name: s.ident.to_string(),
                    vis: vis_str(&s.vis),
                    docs: extract_docs(&s.attrs),
                    derives,
                    serde,
                    generics,
                    fields_kind,
                    fields,
                    cfg_test,
                }
            }
            Item::Enum(e) => {
                let derives = extract_derives(&e.attrs);
                let serde = extract_serde(&e.attrs, &derives);
                if serde.is_some() {
                    self.markers.has_serde = true;
                }
                let generics = self.convert_generics(&e.generics);
                let variants = e
                    .variants
                    .iter()
                    .map(|v| {
                        let (_, fields) = self.convert_fields(&v.fields);
                        let fields_kind = match &v.fields {
                            Fields::Named(_) => "named",
                            Fields::Unnamed(_) => "tuple",
                            Fields::Unit => "unit",
                        }
                        .to_string();
                        VariantAst {
                            name: v.ident.to_string(),
                            fields_kind,
                            fields,
                            discriminant: v.discriminant.as_ref().map(|(_, ex)| self.convert_expr(ex)),
                            docs: extract_docs(&v.attrs),
                            serde: extract_serde(&v.attrs, &[]),
                        }
                    })
                    .collect();
                ItemAst::Enum {
                    name: e.ident.to_string(),
                    vis: vis_str(&e.vis),
                    docs: extract_docs(&e.attrs),
                    derives,
                    serde,
                    generics,
                    variants,
                    cfg_test,
                }
            }
            Item::Trait(t) => {
                self.markers.has_traits = true;
                if t.unsafety.is_some() {
                    self.markers.has_unsafe = true;
                    self.markers.unsafe_count += 1;
                }
                let generics = self.convert_generics(&t.generics);
                let supertraits = t.supertraits.iter().map(|b| compact_tokens(b, 120)).collect();
                let items = t.items.iter().map(|ti| self.convert_trait_item(ti)).collect();
                ItemAst::Trait {
                    name: t.ident.to_string(),
                    vis: vis_str(&t.vis),
                    docs: extract_docs(&t.attrs),
                    generics,
                    supertraits,
                    items,
                    is_unsafe: t.unsafety.is_some(),
                }
            }
            Item::Impl(imp) => {
                if imp.unsafety.is_some() {
                    self.markers.has_unsafe = true;
                    self.markers.unsafe_count += 1;
                }
                let generics = self.convert_generics(&imp.generics);
                let trait_path = imp.trait_.as_ref().map(|(_, path, _)| {
                    self.markers.has_traits = true;
                    self.path_to_type(path)
                });
                let self_ty = self.convert_type(&imp.self_ty);
                let target = self.target.clone();
                let items = imp
                    .items
                    .iter()
                    .filter(|ii| {
                        let attrs = match ii {
                            ImplItem::Fn(f) => Some(f.attrs.as_slice()),
                            ImplItem::Const(c) => Some(c.attrs.as_slice()),
                            ImplItem::Type(t) => Some(t.attrs.as_slice()),
                            ImplItem::Macro(m) => Some(m.attrs.as_slice()),
                            _ => None,
                        };
                        attrs.map(|a| is_cfg_active(a, &target)).unwrap_or(true)
                    })
                    .map(|ii| self.convert_impl_item(ii))
                    .collect();
                ItemAst::Impl {
                    generics,
                    trait_path,
                    self_ty,
                    items,
                    is_unsafe: imp.unsafety.is_some(),
                    is_negative: imp.trait_.as_ref().and_then(|(bang, _, _)| *bang).is_some(),
                }
            }
            Item::Fn(f) => {
                let sig = self.convert_sig(&f.sig);
                let body = Some(self.convert_block(&f.block));
                ItemAst::Fn {
                    vis: vis_str(&f.vis),
                    docs: extract_docs(&f.attrs),
                    sig,
                    body,
                    cfg_test,
                }
            }
            Item::Const(c) => ItemAst::Const {
                name: c.ident.to_string(),
                vis: vis_str(&c.vis),
                docs: extract_docs(&c.attrs),
                ty: self.convert_type(&c.ty),
                value: self.convert_expr(&c.expr),
                is_static: false,
                is_mut: false,
                cfg_test,
            },
            Item::Static(s) => {
                let is_mut = matches!(s.mutability, syn::StaticMutability::Mut(_));
                if is_mut {
                    self.markers.has_unsafe = true;
                }
                ItemAst::Const {
                    name: s.ident.to_string(),
                    vis: vis_str(&s.vis),
                    docs: extract_docs(&s.attrs),
                    ty: self.convert_type(&s.ty),
                    value: self.convert_expr(&s.expr),
                    is_static: true,
                    is_mut,
                    cfg_test,
                }
            }
            Item::Type(ta) => ItemAst::TypeAlias {
                name: ta.ident.to_string(),
                vis: vis_str(&ta.vis),
                docs: extract_docs(&ta.attrs),
                generics: self.convert_generics(&ta.generics),
                ty: self.convert_type(&ta.ty),
            },
            Item::ForeignMod(fm) => {
                let abi = fm
                    .abi
                    .name
                    .as_ref()
                    .map(|l| l.value())
                    .unwrap_or_else(|| "C".to_string());
                self.markers.has_extern_c = true;
                self.markers.extern_count += 1;
                let items = fm
                    .items
                    .iter()
                    .map(|fi| match fi {
                        ForeignItem::Fn(ff) => ForeignItemAst::Fn {
                            vis: vis_str(&ff.vis),
                            docs: extract_docs(&ff.attrs),
                            sig: self.convert_sig(&ff.sig),
                        },
                        ForeignItem::Static(fs) => ForeignItemAst::Static {
                            name: fs.ident.to_string(),
                            vis: vis_str(&fs.vis),
                            ty: self.convert_type(&fs.ty),
                            is_mut: matches!(fs.mutability, syn::StaticMutability::Mut(_)),
                        },
                        ForeignItem::Type(ft) => ForeignItemAst::Type {
                            name: ft.ident.to_string(),
                            vis: vis_str(&ft.vis),
                        },
                        other => ForeignItemAst::Other {
                            raw: compact_tokens(other, 200),
                        },
                    })
                    .collect();
                ItemAst::ExternBlock {
                    abi,
                    items,
                    is_unsafe: fm.unsafety.is_some(),
                }
            }
            Item::Mod(m) => {
                let (is_inline, items) = match &m.content {
                    Some((_, list)) => (true, Some(list.iter().filter_map(|i| self.convert_item(i)).collect())),
                    None => (false, None),
                };
                ItemAst::Mod {
                    name: m.ident.to_string(),
                    vis: vis_str(&m.vis),
                    is_inline,
                    items,
                    cfg_test,
                }
            }
            Item::Use(u) => {
                let tree = compact_tokens(&u.tree, 300);
                let mut entries = Vec::new();
                flatten_use_tree(Vec::new(), &u.tree, &mut entries);
                ItemAst::Use {
                    vis: vis_str(&u.vis),
                    is_glob: tree.ends_with("::*") || entries.iter().any(|e| e.is_glob),
                    tree,
                    entries,
                }
            }
            Item::Macro(m) => {
                self.macro_calls += 1;
                let path = m
                    .mac
                    .path
                    .segments
                    .iter()
                    .map(|s| s.ident.to_string())
                    .collect::<Vec<_>>()
                    .join("::");
                if path == "thread_local" {
                    self.markers.has_thread_local = true;
                }
                if path == "macro_rules" {
                    let mname = m.ident.as_ref().map(|i| i.to_string()).unwrap_or_default();
                    if !mname.is_empty() {
                        if let Some(rule) = extract_simple_macro_rule(&m.mac) {
                            self.local_macros.insert(mname.clone(), rule);
                        }
                    }
                    ItemAst::MacroDef {
                        name: mname,
                        vis: String::new(),
                        raw: compact_tokens(&m.mac, 400),
                    }
                } else {
                    let (macro_ns, parsed_items) = self.parse_macro_item(&path, &m.mac);
                    ItemAst::MacroCall {
                        path,
                        tokens: compact_str(&m.mac.tokens.to_string(), 400),
                        macro_ns,
                        parsed_items,
                    }
                }
            }
            other => ItemAst::Unsupported {
                syn_kind: format!("{:?}", std::mem::discriminant(other)),
                raw: compact_tokens(other, 240),
            },
        })
    }

    fn convert_trait_item(&mut self, ti: &TraitItem) -> TraitItemAst {
        match ti {
            TraitItem::Fn(f) => TraitItemAst::Fn {
                docs: extract_docs(&f.attrs),
                sig: self.convert_sig(&f.sig),
                default_body: f.default.as_ref().map(|b| self.convert_block(b)),
            },
            TraitItem::Type(t) => TraitItemAst::Type {
                name: t.ident.to_string(),
                bounds: t.bounds.iter().map(|b| compact_tokens(b, 120)).collect(),
                default: t.default.as_ref().map(|(_, ty)| self.convert_type(ty)),
            },
            TraitItem::Const(c) => TraitItemAst::Const {
                name: c.ident.to_string(),
                ty: self.convert_type(&c.ty),
                default: c.default.as_ref().map(|(_, ex)| self.convert_expr(ex)),
            },
            other => TraitItemAst::Other {
                raw: compact_tokens(other, 200),
            },
        }
    }

    fn convert_impl_item(&mut self, ii: &ImplItem) -> ImplItemAst {
        match ii {
            ImplItem::Fn(f) => ImplItemAst::Fn {
                vis: vis_str(&f.vis),
                docs: extract_docs(&f.attrs),
                sig: self.convert_sig(&f.sig),
                body: self.convert_block(&f.block),
            },
            ImplItem::Const(c) => ImplItemAst::Const {
                name: c.ident.to_string(),
                vis: vis_str(&c.vis),
                ty: self.convert_type(&c.ty),
                value: self.convert_expr(&c.expr),
            },
            ImplItem::Type(t) => ImplItemAst::Type {
                name: t.ident.to_string(),
                generics: self.convert_generics(&t.generics),
                ty: self.convert_type(&t.ty),
            },
            other => ImplItemAst::Other {
                raw: compact_tokens(other, 200),
            },
        }
    }

    fn convert_fields(&mut self, fields: &Fields) -> (String, Vec<FieldAst>) {
        match fields {
            Fields::Named(named) => (
                "named".to_string(),
                named
                    .named
                    .iter()
                    .map(|f| FieldAst {
                        name: f.ident.as_ref().map(|i| i.to_string()),
                        vis: vis_str(&f.vis),
                        ty: self.convert_type(&f.ty),
                        docs: extract_docs(&f.attrs),
                        serde: extract_serde(&f.attrs, &[]),
                    })
                    .collect(),
            ),
            Fields::Unnamed(unnamed) => (
                "tuple".to_string(),
                unnamed
                    .unnamed
                    .iter()
                    .map(|f| FieldAst {
                        name: None,
                        vis: vis_str(&f.vis),
                        ty: self.convert_type(&f.ty),
                        docs: extract_docs(&f.attrs),
                        serde: extract_serde(&f.attrs, &[]),
                    })
                    .collect(),
            ),
            Fields::Unit => ("unit".to_string(), Vec::new()),
        }
    }

    fn convert_generics(&mut self, g: &Generics) -> GenericsAst {
        let params: Vec<GenericParamAst> = g
            .params
            .iter()
            .map(|p| match p {
                GenericParam::Type(tp) => {
                    self.markers.has_generics = true;
                    GenericParamAst {
                        kind: "type".to_string(),
                        name: tp.ident.to_string(),
                        bounds: tp.bounds.iter().map(|b| compact_tokens(b, 120)).collect(),
                        default: tp.default.as_ref().map(|t| self.convert_type(t)),
                        const_ty: None,
                    }
                }
                GenericParam::Const(cp) => {
                    self.markers.has_generics = true;
                    GenericParamAst {
                        kind: "const".to_string(),
                        name: cp.ident.to_string(),
                        bounds: Vec::new(),
                        default: None,
                        const_ty: Some(self.convert_type(&cp.ty)),
                    }
                }
                GenericParam::Lifetime(lp) => GenericParamAst {
                    kind: "lifetime".to_string(),
                    name: format!("'{}", lp.lifetime.ident),
                    bounds: lp.bounds.iter().map(|l| format!("'{}", l.ident)).collect(),
                    default: None,
                    const_ty: None,
                },
            })
            .collect();
        let where_preds = g
            .where_clause
            .as_ref()
            .map(|wc| wc.predicates.iter().map(|p| compact_tokens(p, 160)).collect())
            .unwrap_or_default();
        let mut callable_bounds = Vec::new();
        for param in g.type_params() {
            if let Some(ty) = self.convert_callable_bound(&param.bounds) {
                callable_bounds.push(CallableBoundAst { name: param.ident.to_string(), ty });
            }
        }
        if let Some(clause) = &g.where_clause {
            for predicate in &clause.predicates {
                let syn::WherePredicate::Type(predicate) = predicate else {
                    continue;
                };
                let Type::Path(path) = &predicate.bounded_ty else {
                    continue;
                };
                if path.qself.is_some() {
                    continue;
                }
                let Some(name) = path.path.get_ident() else {
                    continue;
                };
                if let Some(ty) = self.convert_callable_bound(&predicate.bounds) {
                    callable_bounds.push(CallableBoundAst { name: name.to_string(), ty });
                }
            }
        }
        GenericsAst { params, where_preds, callable_bounds }
    }

    fn convert_sig(&mut self, sig: &syn::Signature) -> FnSigAst {
        if sig.asyncness.is_some() {
            self.markers.has_async = true;
            self.markers.async_count += 1;
        }
        if sig.unsafety.is_some() {
            self.markers.has_unsafe = true;
            self.markers.unsafe_count += 1;
        }
        let abi = sig.abi.as_ref().map(|a| {
            let name = a.name.as_ref().map(|l| l.value()).unwrap_or_else(|| "C".to_string());
            self.markers.has_extern_c = true;
            self.markers.extern_count += 1;
            name
        });
        let params = sig.inputs.iter().map(|arg| self.convert_fn_arg(arg)).collect();
        let ret = match &sig.output {
            ReturnType::Default => None,
            ReturnType::Type(_, ty) => Some(self.convert_type(ty)),
        };
        FnSigAst {
            name: sig.ident.to_string(),
            generics: self.convert_generics(&sig.generics),
            params,
            ret,
            is_async: sig.asyncness.is_some(),
            is_unsafe: sig.unsafety.is_some(),
            is_const: sig.constness.is_some(),
            abi,
            variadic: sig.variadic.is_some(),
        }
    }

    fn convert_fn_arg(&mut self, arg: &FnArg) -> FnParamAst {
        match arg {
            FnArg::Receiver(r) => FnParamAst {
                kind: "self".to_string(),
                name: "self".to_string(),
                is_mut: r.mutability.is_some(),
                is_ref: r.reference.is_some(),
                ty: None,
                pat: None,
            },
            FnArg::Typed(pt) => {
                let (name, is_mut, pat_opt) = match pt.pat.as_ref() {
                    Pat::Ident(pi) => (pi.ident.to_string(), pi.mutability.is_some(), None),
                    other => (String::new(), false, Some(self.convert_pat(other))),
                };
                FnParamAst {
                    kind: "typed".to_string(),
                    name,
                    is_mut,
                    is_ref: false,
                    ty: Some(self.convert_type(&pt.ty)),
                    pat: pat_opt,
                }
            }
        }
    }

    fn path_to_type(&mut self, path: &syn::Path) -> TypeAst {
        let segs: Vec<String> = path.segments.iter().map(|s| s.ident.to_string()).collect();
        let last = path.segments.last();
        let name = last.map(|s| s.ident.to_string()).unwrap_or_default();
        let args = match last.map(|s| &s.arguments) {
            Some(PathArguments::AngleBracketed(ab)) => ab
                .args
                .iter()
                .filter_map(|a| match a {
                    GenericArgument::Type(t) => Some(self.convert_type(t)),
                    GenericArgument::Const(_) => Some(TypeAst {
                        kind: "const_arg".to_string(),
                        ..Default::default()
                    }),
                    _ => None,
                })
                .collect(),
            Some(PathArguments::Parenthesized(p)) => {
                let mut out: Vec<TypeAst> = p.inputs.iter().map(|t| self.convert_type(t)).collect();
                if let ReturnType::Type(_, rt) = &p.output {
                    out.push(self.convert_type(rt));
                }
                out
            }
            _ => Vec::new(),
        };
        let smart_ptr = self.classify_smart_ptr(&name, &args);
        if name == "gpui" || segs.first().map(|s| s.as_str()) == Some("gpui") {
            self.markers.has_gpui = true;
        }
        if segs.first().map(|s| s.as_str()) == Some("tokio") {
            self.markers.has_tokio = true;
        }
        TypeAst {
            kind: "path".to_string(),
            name,
            path: segs,
            args,
            smart_ptr,
            ..Default::default()
        }
    }

    fn classify_smart_ptr(&mut self, name: &str, args: &[TypeAst]) -> String {
        match name {
            "Rc" => {
                self.markers.has_rc = true;
                if args.first().map(|t| t.name.as_str()) == Some("RefCell") {
                    self.markers.has_refcell = true;
                    "rc_refcell".to_string()
                } else {
                    "rc".to_string()
                }
            }
            "Arc" => {
                self.markers.has_arc = true;
                if args.first().map(|t| t.name.as_str()) == Some("Mutex") {
                    self.markers.has_mutex = true;
                    "arc_mutex".to_string()
                } else if args.first().map(|t| t.name.as_str()) == Some("RwLock") {
                    self.markers.has_mutex = true;
                    "arc_rwlock".to_string()
                } else {
                    "arc".to_string()
                }
            }
            "RefCell" => {
                self.markers.has_refcell = true;
                "refcell".to_string()
            }
            "Mutex" => {
                self.markers.has_mutex = true;
                "mutex".to_string()
            }
            "RwLock" => {
                self.markers.has_mutex = true;
                "rwlock".to_string()
            }
            "Box" => "box".to_string(),
            "Cow" => "cow".to_string(),
            "PhantomData" => "phantom".to_string(),
            "Vec" | "VecDeque" | "SmallVec" => "vec".to_string(),
            "Option" => "option".to_string(),
            "Result" => "result".to_string(),
            "BTreeMap" | "HashMap" | "IndexMap" => "map".to_string(),
            "BTreeSet" | "HashSet" => "set".to_string(),
            "String" => "string".to_string(),
            _ => String::new(),
        }
    }

    fn convert_type(&mut self, ty: &Type) -> TypeAst {
        match ty {
            Type::Path(tp) => self.path_to_type(&tp.path),
            Type::Reference(tr) => TypeAst {
                kind: "ref".to_string(),
                elem: Some(Box::new(self.convert_type(&tr.elem))),
                is_mut: tr.mutability.is_some(),
                lifetime: tr.lifetime.as_ref().map(|l| format!("'{}", l.ident)),
                ..Default::default()
            },
            Type::Slice(ts) => TypeAst {
                kind: "slice".to_string(),
                elem: Some(Box::new(self.convert_type(&ts.elem))),
                ..Default::default()
            },
            Type::Array(ta) => TypeAst {
                kind: "array".to_string(),
                elem: Some(Box::new(self.convert_type(&ta.elem))),
                len: Some(compact_tokens(&ta.len, 60)),
                len_expr: Some(Box::new(self.convert_expr(&ta.len))),
                ..Default::default()
            },
            Type::Tuple(tt) => {
                if tt.elems.is_empty() {
                    TypeAst {
                        kind: "unit".to_string(),
                        name: "()".to_string(),
                        ..Default::default()
                    }
                } else {
                    TypeAst {
                        kind: "tuple".to_string(),
                        elems: tt.elems.iter().map(|t| self.convert_type(t)).collect(),
                        ..Default::default()
                    }
                }
            }
            Type::BareFn(bf) => TypeAst {
                kind: "fn_ptr".to_string(),
                elems: bf.inputs.iter().map(|a| self.convert_type(&a.ty)).collect(),
                ret: match &bf.output {
                    ReturnType::Default => None,
                    ReturnType::Type(_, rt) => Some(Box::new(self.convert_type(rt))),
                },
                ..Default::default()
            },
            Type::ImplTrait(it) => {
                self.markers.has_traits = true;
                if let Some(ty) = self.convert_future_bound(&it.bounds) {
                    return ty;
                }
                let (elems, ret) = self.extract_fn_trait_sig(&it.bounds);
                let args = if elems.is_empty() && ret.is_none() {
                    self.extract_first_trait_args(&it.bounds)
                } else {
                    Vec::new()
                };
                TypeAst {
                    kind: "impl_trait".to_string(),
                    args,
                    elems,
                    ret,
                    trait_bounds: it.bounds.iter().map(bound_to_string).collect(),
                    raw: compact_tokens(it, 160),
                    ..Default::default()
                }
            }
            Type::TraitObject(to) => {
                self.markers.has_traits = true;
                self.markers.has_dyn_trait = true;
                if let Some(ty) = self.convert_future_bound(&to.bounds) {
                    return ty;
                }
                let (elems, ret) = self.extract_fn_trait_sig(&to.bounds);
                let args = if elems.is_empty() && ret.is_none() {
                    self.extract_first_trait_args(&to.bounds)
                } else {
                    Vec::new()
                };
                TypeAst {
                    kind: "dyn_trait".to_string(),
                    args,
                    elems,
                    ret,
                    trait_bounds: to.bounds.iter().map(bound_to_string).collect(),
                    raw: compact_tokens(to, 160),
                    ..Default::default()
                }
            }
            Type::Ptr(tp) => {
                self.markers.has_unsafe = true;
                TypeAst {
                    kind: "raw_ptr".to_string(),
                    elem: Some(Box::new(self.convert_type(&tp.elem))),
                    is_mut: tp.mutability.is_some(),
                    ..Default::default()
                }
            }
            Type::Never(_) => TypeAst {
                kind: "never".to_string(),
                name: "!".to_string(),
                ..Default::default()
            },
            Type::Infer(_) => TypeAst {
                kind: "infer".to_string(),
                name: "_".to_string(),
                ..Default::default()
            },
            Type::Paren(p) => self.convert_type(&p.elem),
            Type::Group(g) => self.convert_type(&g.elem),
            Type::Macro(m) => TypeAst {
                kind: "macro".to_string(),
                raw: compact_tokens(&m.mac, 120),
                ..Default::default()
            },
            other => TypeAst {
                kind: "other".to_string(),
                raw: compact_tokens(other, 120),
                ..Default::default()
            },
        }
    }

    fn convert_block(&mut self, block: &Block) -> BlockAst {
        BlockAst {
            stmts: block.stmts.iter().map(|s| self.convert_stmt(s)).collect(),
        }
    }

    fn convert_stmt(&mut self, stmt: &Stmt) -> StmtAst {
        match stmt {
            Stmt::Local(loc) => {
                let (pat, ty) = match &loc.pat {
                    Pat::Type(pt) => (self.convert_pat(&pt.pat), Some(self.convert_type(&pt.ty))),
                    other => (self.convert_pat(other), None),
                };
                let (init, diverge) = match &loc.init {
                    Some(li) => (
                        Some(self.convert_expr(&li.expr)),
                        li.diverge.as_ref().map(|(_, ex)| match ex.as_ref() {
                            Expr::Block(eb) => self.convert_block(&eb.block),
                            other => BlockAst {
                                stmts: vec![StmtAst::Expr {
                                    expr: self.convert_expr(other),
                                    has_semi: false,
                                }],
                            },
                        }),
                    ),
                    None => (None, None),
                };
                StmtAst::Let {
                    pat,
                    ty,
                    init,
                    diverge,
                }
            }
            Stmt::Item(item) => StmtAst::Item {
                item: Box::new(self.convert_item(item).unwrap_or_else(|| ItemAst::Unsupported {
                    syn_kind: "cfg_test".to_string(),
                    raw: String::new(),
                })),
            },
            Stmt::Expr(expr, semi) => StmtAst::Expr {
                expr: self.convert_expr(expr),
                has_semi: semi.is_some(),
            },
            Stmt::Macro(sm) => {
                self.macro_calls += 1;
                StmtAst::Expr {
                    expr: self.convert_macro(&sm.mac),
                    has_semi: sm.semi_token.is_some(),
                }
            }
        }
    }

    fn convert_pat(&mut self, pat: &Pat) -> PatAst {
        match pat {
            Pat::Ident(pi) => PatAst {
                kind: "ident".to_string(),
                name: pi.ident.to_string(),
                is_mut: pi.mutability.is_some(),
                is_ref: pi.by_ref.is_some(),
                subpat: pi.subpat.as_ref().map(|(_, p)| Box::new(self.convert_pat(p))),
                ..Default::default()
            },
            Pat::Wild(_) => PatAst {
                kind: "wild".to_string(),
                name: "_".to_string(),
                ..Default::default()
            },
            Pat::Lit(pl) => PatAst {
                kind: "lit".to_string(),
                lit: Some(convert_lit(&pl.lit)),
                ..Default::default()
            },
            Pat::Path(pp) => PatAst {
                kind: "path".to_string(),
                path: pp.path.segments.iter().map(|s| s.ident.to_string()).collect(),
                ..Default::default()
            },
            Pat::Tuple(pt) => PatAst {
                kind: "tuple".to_string(),
                elems: pt.elems.iter().map(|p| self.convert_pat(p)).collect(),
                ..Default::default()
            },
            Pat::Slice(ps) => PatAst {
                kind: "slice".to_string(),
                elems: ps.elems.iter().map(|p| self.convert_pat(p)).collect(),
                ..Default::default()
            },
            Pat::TupleStruct(pts) => PatAst {
                kind: "tuple_struct".to_string(),
                path: pts.path.segments.iter().map(|s| s.ident.to_string()).collect(),
                elems: pts.elems.iter().map(|p| self.convert_pat(p)).collect(),
                ..Default::default()
            },
            Pat::Struct(ps) => PatAst {
                kind: "struct".to_string(),
                path: ps.path.segments.iter().map(|s| s.ident.to_string()).collect(),
                fields: ps
                    .fields
                    .iter()
                    .map(|fp| FieldPatAst {
                        name: member_str(&fp.member),
                        pat: self.convert_pat(&fp.pat),
                    })
                    .collect(),
                rest: ps.rest.is_some(),
                ..Default::default()
            },
            Pat::Or(po) => PatAst {
                kind: "or".to_string(),
                elems: po.cases.iter().map(|p| self.convert_pat(p)).collect(),
                ..Default::default()
            },
            Pat::Reference(pr) => PatAst {
                kind: "ref".to_string(),
                is_mut: pr.mutability.is_some(),
                subpat: Some(Box::new(self.convert_pat(&pr.pat))),
                ..Default::default()
            },
            Pat::Rest(_) => PatAst {
                kind: "rest".to_string(),
                ..Default::default()
            },
            Pat::Range(pr) => PatAst {
                kind: "range".to_string(),
                start: pr.start.as_ref().map(|e| Box::new(self.convert_expr(e))),
                end: pr.end.as_ref().map(|e| Box::new(self.convert_expr(e))),
                inclusive: matches!(pr.limits, syn::RangeLimits::Closed(_)),
                ..Default::default()
            },
            Pat::Paren(p) => self.convert_pat(&p.pat),
            Pat::Type(pt) => self.convert_pat(&pt.pat),
            other => PatAst {
                kind: "other".to_string(),
                raw: compact_tokens(other, 120),
                ..Default::default()
            },
        }
    }

    fn convert_expr(&mut self, expr: &Expr) -> ExprAst {
        match expr {
            Expr::Lit(ExprLit { lit, .. }) => ExprAst {
                kind: "lit".to_string(),
                lit: Some(convert_lit(lit)),
                ..Default::default()
            },
            Expr::Path(ep) => {
                let path: Vec<String> = ep.path.segments.iter().map(|s| s.ident.to_string()).collect();
                if path.first().map(|s| s.as_str()) == Some("tokio") {
                    self.markers.has_tokio = true;
                }
                if path.iter().any(|s| s == "gpui") {
                    self.markers.has_gpui = true;
                }
                let mut turbofish = Vec::new();
                let mut const_args = Vec::new();
                if let Some(PathArguments::AngleBracketed(arguments)) =
                    ep.path.segments.last().map(|segment| &segment.arguments)
                {
                    for argument in &arguments.args {
                        match argument {
                            GenericArgument::Type(ty) => turbofish.push(self.convert_type(ty)),
                            GenericArgument::Const(expr) => const_args.push(self.convert_expr(expr)),
                            _ => {}
                        }
                    }
                }
                ExprAst {
                    kind: "path".to_string(),
                    path,
                    turbofish,
                    const_args,
                    ..Default::default()
                }
            }
            Expr::Field(ef) => ExprAst {
                kind: "field".to_string(),
                receiver: Some(Box::new(self.convert_expr(&ef.base))),
                name: member_str(&ef.member),
                ..Default::default()
            },
            Expr::Index(ei) => ExprAst {
                kind: "index".to_string(),
                receiver: Some(Box::new(self.convert_expr(&ei.expr))),
                expr: Some(Box::new(self.convert_expr(&ei.index))),
                ..Default::default()
            },
            Expr::Call(ec) => ExprAst {
                kind: "call".to_string(),
                receiver: Some(Box::new(self.convert_expr(&ec.func))),
                args: ec.args.iter().map(|a| self.convert_expr(a)).collect(),
                ..Default::default()
            },
            Expr::MethodCall(mc) => ExprAst {
                kind: "method_call".to_string(),
                receiver: Some(Box::new(self.convert_expr(&mc.receiver))),
                name: mc.method.to_string(),
                turbofish: mc
                    .turbofish
                    .as_ref()
                    .map(|tf| {
                        tf.args
                            .iter()
                            .filter_map(|a| match a {
                                GenericArgument::Type(t) => Some(self.convert_type(t)),
                                _ => None,
                            })
                            .collect()
                    })
                    .unwrap_or_default(),
                args: mc.args.iter().map(|a| self.convert_expr(a)).collect(),
                ..Default::default()
            },
            Expr::Closure(cl) => {
                let params = cl
                    .inputs
                    .iter()
                    .map(|p| match p {
                        Pat::Type(pt) => {
                            let (name, is_mut, pat_opt) = match pt.pat.as_ref() {
                                Pat::Ident(pi) => (pi.ident.to_string(), pi.mutability.is_some(), None),
                                other => (String::new(), false, Some(self.convert_pat(other))),
                            };
                            FnParamAst {
                                kind: "typed".to_string(),
                                name,
                                is_mut,
                                is_ref: false,
                                ty: Some(self.convert_type(&pt.ty)),
                                pat: pat_opt,
                            }
                        }
                        Pat::Ident(pi) => FnParamAst {
                            kind: "typed".to_string(),
                            name: pi.ident.to_string(),
                            is_mut: pi.mutability.is_some(),
                            is_ref: pi.by_ref.is_some(),
                            ty: None,
                            pat: None,
                        },
                        other => FnParamAst {
                            kind: "typed".to_string(),
                            name: String::new(),
                            is_mut: false,
                            is_ref: false,
                            ty: None,
                            pat: Some(self.convert_pat(other)),
                        },
                    })
                    .collect();
                let ret = match &cl.output {
                    ReturnType::Default => None,
                    ReturnType::Type(_, t) => Some(self.convert_type(t)),
                };
                ExprAst {
                    kind: "closure".to_string(),
                    params,
                    ty: ret,
                    expr: Some(Box::new(self.convert_expr(&cl.body))),
                    is_move: cl.capture.is_some(),
                    is_async: cl.asyncness.is_some(),
                    ..Default::default()
                }
            }
            Expr::Block(eb) => ExprAst {
                kind: "block".to_string(),
                block: Some(self.convert_block(&eb.block)),
                ..Default::default()
            },
            Expr::If(ei) => {
                let else_branch = ei.else_branch.as_ref().map(|(_, ex)| Box::new(self.convert_expr(ex)));
                let then_branch = Some(self.convert_block(&ei.then_branch));
                match ei.cond.as_ref() {
                    Expr::Let(el) => ExprAst {
                        kind: "if_let".to_string(),
                        pat: Some(Box::new(self.convert_pat(&el.pat))),
                        expr: Some(Box::new(self.convert_expr(&el.expr))),
                        then_branch,
                        else_branch,
                        ..Default::default()
                    },
                    other => ExprAst {
                        kind: "if".to_string(),
                        cond: Some(Box::new(self.convert_expr(other))),
                        then_branch,
                        else_branch,
                        ..Default::default()
                    },
                }
            }
            Expr::Let(el) => ExprAst {
                kind: "let".to_string(),
                pat: Some(Box::new(self.convert_pat(&el.pat))),
                expr: Some(Box::new(self.convert_expr(&el.expr))),
                ..Default::default()
            },
            Expr::Match(em) => ExprAst {
                kind: "match".to_string(),
                expr: Some(Box::new(self.convert_expr(&em.expr))),
                arms: em
                    .arms
                    .iter()
                    .map(|a| MatchArmAst {
                        pat: self.convert_pat(&a.pat),
                        guard: a.guard.as_ref().map(|(_, g)| self.convert_expr(g)),
                        body: self.convert_expr(&a.body),
                    })
                    .collect(),
                ..Default::default()
            },
            Expr::While(ew) => match ew.cond.as_ref() {
                Expr::Let(el) => ExprAst {
                    kind: "while_let".to_string(),
                    pat: Some(Box::new(self.convert_pat(&el.pat))),
                    expr: Some(Box::new(self.convert_expr(&el.expr))),
                    block: Some(self.convert_block(&ew.body)),
                    ..Default::default()
                },
                other => ExprAst {
                    kind: "while".to_string(),
                    cond: Some(Box::new(self.convert_expr(other))),
                    block: Some(self.convert_block(&ew.body)),
                    ..Default::default()
                },
            },
            Expr::ForLoop(ef) => ExprAst {
                kind: "for".to_string(),
                pat: Some(Box::new(self.convert_pat(&ef.pat))),
                expr: Some(Box::new(self.convert_expr(&ef.expr))),
                block: Some(self.convert_block(&ef.body)),
                ..Default::default()
            },
            Expr::Loop(el) => ExprAst {
                kind: "loop".to_string(),
                block: Some(self.convert_block(&el.body)),
                ..Default::default()
            },
            Expr::Return(er) => ExprAst {
                kind: "return".to_string(),
                expr: er.expr.as_ref().map(|e| Box::new(self.convert_expr(e))),
                ..Default::default()
            },
            Expr::Break(eb) => ExprAst {
                kind: "break".to_string(),
                expr: eb.expr.as_ref().map(|e| Box::new(self.convert_expr(e))),
                ..Default::default()
            },
            Expr::Continue(_) => ExprAst {
                kind: "continue".to_string(),
                ..Default::default()
            },
            Expr::Try(et) => ExprAst {
                kind: "try".to_string(),
                expr: Some(Box::new(self.convert_expr(&et.expr))),
                ..Default::default()
            },
            Expr::Await(ea) => {
                self.markers.has_async = true;
                self.markers.async_count += 1;
                ExprAst {
                    kind: "await".to_string(),
                    expr: Some(Box::new(self.convert_expr(&ea.base))),
                    ..Default::default()
                }
            }
            Expr::Async(ea) => {
                self.markers.has_async = true;
                self.markers.async_count += 1;
                ExprAst {
                    kind: "async".to_string(),
                    block: Some(self.convert_block(&ea.block)),
                    is_move: ea.capture.is_some(),
                    ..Default::default()
                }
            }
            Expr::Unsafe(eu) => {
                self.markers.has_unsafe = true;
                self.markers.unsafe_count += 1;
                ExprAst {
                    kind: "unsafe".to_string(),
                    block: Some(self.convert_block(&eu.block)),
                    ..Default::default()
                }
            }
            Expr::Cast(ec) => ExprAst {
                kind: "cast".to_string(),
                expr: Some(Box::new(self.convert_expr(&ec.expr))),
                ty: Some(self.convert_type(&ec.ty)),
                ..Default::default()
            },
            Expr::Reference(er) => ExprAst {
                kind: "ref".to_string(),
                expr: Some(Box::new(self.convert_expr(&er.expr))),
                is_mut: er.mutability.is_some(),
                ..Default::default()
            },
            Expr::Unary(eu) => {
                let op = match eu.op {
                    syn::UnOp::Deref(_) => "*",
                    syn::UnOp::Not(_) => "!",
                    syn::UnOp::Neg(_) => "-",
                    _ => "?",
                }
                .to_string();
                ExprAst {
                    kind: if op == "*" { "deref" } else { "unary" }.to_string(),
                    op,
                    expr: Some(Box::new(self.convert_expr(&eu.expr))),
                    ..Default::default()
                }
            }
            Expr::Binary(eb) => ExprAst {
                kind: "binary".to_string(),
                op: bin_op_str(&eb.op).to_string(),
                left: Some(Box::new(self.convert_expr(&eb.left))),
                right: Some(Box::new(self.convert_expr(&eb.right))),
                ..Default::default()
            },
            Expr::Assign(ea) => ExprAst {
                kind: "assign".to_string(),
                left: Some(Box::new(self.convert_expr(&ea.left))),
                right: Some(Box::new(self.convert_expr(&ea.right))),
                ..Default::default()
            },
            Expr::Struct(es) => ExprAst {
                kind: "struct".to_string(),
                path: es.path.segments.iter().map(|s| s.ident.to_string()).collect(),
                fields: es
                    .fields
                    .iter()
                    .map(|fv| FieldValueAst {
                        name: member_str(&fv.member),
                        value: self.convert_expr(&fv.expr),
                    })
                    .collect(),
                rest: es.rest.as_ref().map(|r| Box::new(self.convert_expr(r))),
                ..Default::default()
            },
            Expr::Tuple(et) => ExprAst {
                kind: "tuple".to_string(),
                args: et.elems.iter().map(|e| self.convert_expr(e)).collect(),
                ..Default::default()
            },
            Expr::Array(ea) => ExprAst {
                kind: "array".to_string(),
                args: ea.elems.iter().map(|e| self.convert_expr(e)).collect(),
                ..Default::default()
            },
            Expr::Repeat(er) => ExprAst {
                kind: "repeat".to_string(),
                expr: Some(Box::new(self.convert_expr(&er.expr))),
                right: Some(Box::new(self.convert_expr(&er.len))),
                repeat_const: is_const_block(&er.expr),
                ..Default::default()
            },
            Expr::Range(er) => ExprAst {
                kind: "range".to_string(),
                left: er.start.as_ref().map(|e| Box::new(self.convert_expr(e))),
                right: er.end.as_ref().map(|e| Box::new(self.convert_expr(e))),
                inclusive: matches!(er.limits, syn::RangeLimits::Closed(_)),
                ..Default::default()
            },
            Expr::Macro(em) => {
                self.macro_calls += 1;
                self.convert_macro(&em.mac)
            }
            Expr::Paren(ep) => self.convert_expr(&ep.expr),
            Expr::Group(eg) => self.convert_expr(&eg.expr),
            Expr::Const(ec) => ExprAst {
                kind: "block".to_string(),
                block: Some(self.convert_block(&ec.block)),
                ..Default::default()
            },
            Expr::Infer(_) => ExprAst {
                kind: "infer".to_string(),
                raw: "_".to_string(),
                ..Default::default()
            },
            Expr::RawAddr(ra) => {
                self.markers.has_unsafe = true;
                ExprAst {
                    kind: "raw_addr".to_string(),
                    is_mut: matches!(ra.mutability, syn::PointerMutability::Mut(_)),
                    expr: Some(Box::new(self.convert_expr(&ra.expr))),
                    raw: compact_tokens(ra, 120),
                    ..Default::default()
                }
            }
            Expr::TryBlock(tb) => ExprAst {
                kind: "block".to_string(),
                block: Some(self.convert_block(&tb.block)),
                ..Default::default()
            },
            Expr::Yield(ey) => ExprAst {
                kind: "yield".to_string(),
                expr: ey.expr.as_ref().map(|e| Box::new(self.convert_expr(e))),
                ..Default::default()
            },
            other => ExprAst {
                kind: "other".to_string(),
                raw: compact_tokens(other, 160),
                ..Default::default()
            },
        }
    }

    fn extract_first_trait_args(
        &mut self,
        bounds: &Punctuated<TypeParamBound, Token![+]>,
    ) -> Vec<TypeAst> {
        for b in bounds {
            if let TypeParamBound::Trait(tb) = b {
                if let Some(seg) = tb.path.segments.last() {
                    let name = seg.ident.to_string();
                    if matches!(name.as_str(), "Send" | "Sync" | "Sized" | "Unpin") {
                        continue;
                    }
                    if let PathArguments::AngleBracketed(ab) = &seg.arguments {
                        return ab
                            .args
                            .iter()
                            .filter_map(|a| match a {
                                GenericArgument::Type(t) => Some(self.convert_type(t)),
                                _ => None,
                            })
                            .collect();
                    }
                    return Vec::new();
                }
            }
        }
        Vec::new()
    }

    fn convert_future_bound(
        &mut self,
        bounds: &Punctuated<TypeParamBound, Token![+]>,
    ) -> Option<TypeAst> {
        for bound in bounds {
            let TypeParamBound::Trait(bound) = bound else { continue };
            let Some(segment) = bound.path.segments.last() else { continue };
            if segment.ident != "Future" {
                continue;
            }
            if let PathArguments::AngleBracketed(args) = &segment.arguments {
                for arg in &args.args {
                    if let GenericArgument::AssocType(assoc) = arg {
                        if assoc.ident == "Output" {
                            return Some(TypeAst {
                                kind: "future".to_string(),
                                elem: Some(Box::new(self.convert_type(&assoc.ty))),
                                ..Default::default()
                            });
                        }
                    }
                }
            }
        }
        None
    }

    fn convert_callable_bound(
        &mut self,
        bounds: &Punctuated<TypeParamBound, Token![+]>,
    ) -> Option<TypeAst> {
        let (elems, ret) = self.extract_fn_trait_sig(bounds);
        if ret.is_some() {
            return Some(TypeAst { kind: "fn_ptr".to_string(), elems, ret, ..Default::default() });
        }
        self.convert_future_bound(bounds)
    }

    fn extract_fn_trait_sig(
        &mut self,
        bounds: &Punctuated<TypeParamBound, Token![+]>,
    ) -> (Vec<TypeAst>, Option<Box<TypeAst>>) {
        for b in bounds {
            if let TypeParamBound::Trait(tb) = b {
                if let Some(seg) = tb.path.segments.last() {
                    let name = seg.ident.to_string();
                    if matches!(name.as_str(), "Fn" | "FnMut" | "FnOnce") {
                        if let PathArguments::Parenthesized(p) = &seg.arguments {
                            let elems = p.inputs.iter().map(|t| self.convert_type(t)).collect();
                            let ret = match &p.output {
                                ReturnType::Default => Some(Box::new(TypeAst {
                                    kind: "unit".to_string(),
                                    name: "()".to_string(),
                                    ..Default::default()
                                })),
                                ReturnType::Type(_, rt) => Some(Box::new(self.convert_type(rt))),
                            };
                            return (elems, ret);
                        }
                    }
                }
            }
        }
        (Vec::new(), None)
    }

    fn convert_macro(&mut self, mac: &syn::Macro) -> ExprAst {
        let macro_name = mac
            .path
            .segments
            .iter()
            .map(|s| s.ident.to_string())
            .collect::<Vec<_>>()
            .join("::");
        let mut args = Vec::new();
        if matches!(
            macro_name.as_str(),
            "vec"
                | "format"
                | "println"
                | "eprintln"
                | "print"
                | "eprint"
                | "panic"
                | "assert"
                | "assert_eq"
                | "assert_ne"
                | "debug_assert"
                | "debug_assert_eq"
                | "debug_assert_ne"
                | "unreachable"
                | "concat"
                | "include_str"
                | "include_bytes"
                | "write"
                | "writeln"
                | "format_args"
                | "dbg"
                | "env"
                | "tokio::pin"
                | "pin"
                | "log::warn"
                | "log::info"
                | "log::debug"
                | "log::error"
                | "tracing::warn"
                | "tracing::info"
                | "tracing::debug"
                | "tracing::error"
        ) {
            if let Ok(parsed) = mac.parse_body_with(Punctuated::<Expr, Token![,]>::parse_terminated) {
                args = parsed.iter().map(|e| self.convert_expr(e)).collect();
            } else if macro_name == "vec" {
                if let Ok((val, cnt)) = mac.parse_body_with(|input: syn::parse::ParseStream| {
                    let e: Expr = input.parse()?;
                    input.parse::<Token![;]>()?;
                    let n: Expr = input.parse()?;
                    Ok((e, n))
                }) {
                    return ExprAst {
                        kind: "macro".to_string(),
                        macro_name: "vec_repeat".to_string(),
                        args: vec![self.convert_expr(&val), self.convert_expr(&cnt)],
                        macro_tokens: compact_str(&mac.tokens.to_string(), 240),
                        ..Default::default()
                    };
                }
            }
        } else if macro_name == "json" || macro_name == "serde_json::json" {
            if let Ok(json_ast) = mac.parse_body_with(|input: syn::parse::ParseStream| {
                self.parse_json_value(input)
            }) {
                return ExprAst {
                    kind: "macro".to_string(),
                    macro_name,
                    expr: Some(Box::new(json_ast)),
                    macro_tokens: compact_str(&mac.tokens.to_string(), 240),
                    ..Default::default()
                };
            }
        } else if macro_name == "thread_local" {
            self.markers.has_thread_local = true;
            let (_, parsed_items) = self.parse_macro_item(&macro_name, mac);
            return ExprAst {
                kind: "macro".to_string(),
                macro_name,
                macro_items: parsed_items,
                macro_tokens: compact_str(&mac.tokens.to_string(), 240),
                ..Default::default()
            };
        } else if macro_name == "cfg" {
            if let Some(val) = eval_cfg_tokens(&mac.tokens, &self.target) {
                return ExprAst {
                    kind: "lit".to_string(),
                    lit: Some(LitAst {
                        kind: "bool".to_string(),
                        value: if val { "true" } else { "false" }.to_string(),
                        suffix: String::new(),
                    }),
                    ..Default::default()
                };
            }
        } else if macro_name == "tokio::select" || macro_name == "select" {
            if let Some((biased, branches)) = parse_select_branches(mac) {
                let mut futs = Vec::new();
                let mut arms = Vec::new();
                for br in branches {
                    futs.push(self.convert_expr(&br.future));
                    arms.push(MatchArmAst {
                        pat: self.convert_pat(&br.pat),
                        guard: br.guard.as_ref().map(|g| self.convert_expr(g)),
                        body: self.convert_expr(&br.body),
                    });
                }
                return ExprAst {
                    kind: "macro".to_string(),
                    macro_name: "tokio::select".to_string(),
                    args: futs,
                    arms,
                    is_mut: biased,
                    macro_tokens: compact_str(&mac.tokens.to_string(), 240),
                    ..Default::default()
                };
            }
        } else if macro_name == "matches" {
            // Try parsing `matches!(expr, pat [if guard] [,])`
            let parsed = mac.parse_body_with(|input: syn::parse::ParseStream| {
                let ex: Expr = input.parse()?;
                let _: Token![,] = input.parse()?;
                let pat = Pat::parse_multi_with_leading_vert(input)?;
                let guard = if input.peek(Token![if]) {
                    let _: Token![if] = input.parse()?;
                    Some(input.parse::<Expr>()?)
                } else {
                    None
                };
                let _ = input.parse::<Option<Token![,]>>();
                Ok((ex, pat, guard))
            });
            if let Ok((ex, pat, guard)) = parsed {
                return ExprAst {
                    kind: "macro".to_string(),
                    macro_name,
                    expr: Some(Box::new(self.convert_expr(&ex))),
                    pat: Some(Box::new(self.convert_pat(&pat))),
                    cond: guard.as_ref().map(|g| Box::new(self.convert_expr(g))),
                    ..Default::default()
                };
            }
        }
        ExprAst {
            kind: "macro".to_string(),
            macro_name,
            args,
            macro_tokens: if mac.tokens.is_empty() {
                String::new()
            } else {
                compact_str(&mac.tokens.to_string(), 240)
            },
            ..Default::default()
        }
    }

    fn parse_macro_item(&mut self, path: &str, mac: &syn::Macro) -> (String, Vec<ItemAst>) {
        if path == "thread_local" || path == "std::thread_local" {
            let parsed = mac.parse_body_with(|input: syn::parse::ParseStream| {
                let mut out = Vec::new();
                while !input.is_empty() {
                    let st: syn::ItemStatic = input.parse()?;
                    out.push(st);
                }
                Ok(out)
            });
            if let Ok(statics) = parsed {
                let mut items = Vec::new();
                for st in statics {
                    let unwrapped = match &*st.expr {
                        Expr::Const(c) if c.block.stmts.len() == 1 => {
                            if let syn::Stmt::Expr(inner, _) = &c.block.stmts[0] {
                                inner.clone()
                            } else {
                                (*st.expr).clone()
                            }
                        }
                        other => other.clone(),
                    };
                    items.push(ItemAst::Const {
                        name: st.ident.to_string(),
                        vis: vis_str(&st.vis),
                        docs: extract_docs(&st.attrs),
                        ty: self.convert_type(&st.ty),
                        value: self.convert_expr(&unwrapped),
                        is_static: true,
                        is_mut: true,
                        cfg_test: false,
                    });
                }
                return (String::new(), items);
            }
        } else if path == "tokio::task_local" || path == "task_local" {
            let parsed = mac.parse_body_with(|input: syn::parse::ParseStream| {
                let mut out = Vec::new();
                while !input.is_empty() {
                    let attrs = input.call(Attribute::parse_outer)?;
                    let vis: syn::Visibility = input.parse()?;
                    let _static: Token![static] = input.parse()?;
                    let ident: syn::Ident = input.parse()?;
                    let _colon: Token![:] = input.parse()?;
                    let ty: Type = input.parse()?;
                    let _semi: Token![;] = input.parse()?;
                    out.push((attrs, vis, ident, ty));
                }
                Ok(out)
            });
            if let Ok(entries) = parsed {
                let mut items = Vec::new();
                for (attrs, vis, ident, ty) in entries {
                    items.push(ItemAst::Const {
                        name: ident.to_string(),
                        vis: vis_str(&vis),
                        docs: extract_docs(&attrs),
                        ty: TypeAst {
                            kind: "path".to_string(),
                            name: "Option".to_string(),
                            path: vec!["Option".to_string()],
                            args: vec![self.convert_type(&ty)],
                            smart_ptr: "option".to_string(),
                            ..Default::default()
                        },
                        value: ExprAst {
                            kind: "path".to_string(),
                            path: vec!["None".to_string()],
                            ..Default::default()
                        },
                        is_static: true,
                        is_mut: true,
                        cfg_test: false,
                    });
                }
                return ("tokio::task_local".to_string(), items);
            }
        } else if path == "actions" || path == "gpui::actions" {
            let parsed = mac.parse_body_with(|input: syn::parse::ParseStream| {
                let ns: syn::Ident = input.parse()?;
                let _: Token![,] = input.parse()?;
                let inner;
                syn::bracketed!(inner in input);
                let names = Punctuated::<syn::Ident, Token![,]>::parse_terminated(&inner)?;
                let _ = input.parse::<Option<Token![,]>>();
                Ok((ns.to_string(), names.into_iter().map(|i| i.to_string()).collect::<Vec<_>>()))
            });
            if let Ok((ns, names)) = parsed {
                let mut items = Vec::new();
                for n in names {
                    items.push(ItemAst::Struct {
                        name: n,
                        vis: "pub".to_string(),
                        docs: vec![format!("gpui_action:{ns}")],
                        derives: vec!["Clone".to_string(), "PartialEq".to_string()],
                        serde: None,
                        generics: GenericsAst::default(),
                        fields_kind: "unit".to_string(),
                        fields: Vec::new(),
                        cfg_test: false,
                    });
                }
                return (ns, items);
            }
        } else if path == "define_slice" || path.ends_with("::define_slice") {
            if let Some(file) = expand_define_slice_items(mac) {
                let items: Vec<ItemAst> = file
                    .items
                    .iter()
                    .filter_map(|i| self.convert_item(i))
                    .collect();
                if !items.is_empty() {
                    return ("define_slice".to_string(), items);
                }
            }
        } else if let Some(rule) = self.local_macros.get(path).cloned() {
            if let Some(file) = expand_simple_macro_items(&rule, mac) {
                let items: Vec<ItemAst> = file
                    .items
                    .iter()
                    .filter_map(|i| self.convert_item(i))
                    .collect();
                if !items.is_empty() {
                    return ("macro_rules".to_string(), items);
                }
            }
        }
        (String::new(), Vec::new())
    }

    fn parse_json_value(&mut self, input: syn::parse::ParseStream) -> syn::Result<ExprAst> {
        if input.peek(syn::token::Brace) {
            let inner;
            syn::braced!(inner in input);
            let mut fields = Vec::new();
            while !inner.is_empty() {
                let key = if inner.peek(syn::LitStr) {
                    let s: syn::LitStr = inner.parse()?;
                    s.value()
                } else if inner.peek(syn::Ident) {
                    let id: syn::Ident = inner.parse()?;
                    id.to_string()
                } else {
                    let tt: proc_macro2::TokenTree = inner.parse()?;
                    tt.to_string()
                };
                let _: Token![:] = inner.parse()?;
                let val = self.parse_json_value(&inner)?;
                fields.push(FieldValueAst { name: key, value: val });
                if inner.peek(Token![,]) {
                    let _: Token![,] = inner.parse()?;
                } else {
                    break;
                }
            }
            return Ok(ExprAst {
                kind: "json_object".to_string(),
                fields,
                ..Default::default()
            });
        }
        if input.peek(syn::token::Bracket) {
            let inner;
            syn::bracketed!(inner in input);
            let mut args = Vec::new();
            while !inner.is_empty() {
                args.push(self.parse_json_value(&inner)?);
                if inner.peek(Token![,]) {
                    let _: Token![,] = inner.parse()?;
                } else {
                    break;
                }
            }
            return Ok(ExprAst {
                kind: "json_array".to_string(),
                args,
                ..Default::default()
            });
        }
        if input.peek(syn::Ident) {
            let fork = input.fork();
            let id: syn::Ident = fork.parse()?;
            if id == "null" && (fork.is_empty() || fork.peek(Token![,])) {
                let _: syn::Ident = input.parse()?;
                return Ok(ExprAst {
                    kind: "json_null".to_string(),
                    ..Default::default()
                });
            }
        }
        // Parse a Rust expression up to the next top-level comma or end of stream.
        let mut tokens = proc_macro2::TokenStream::new();
        while !input.is_empty() && !input.peek(Token![,]) {
            let tt: proc_macro2::TokenTree = input.parse()?;
            tokens.extend(std::iter::once(tt));
        }
        let ex: Expr = syn::parse2(tokens)?;
        Ok(ExprAst {
            kind: "json_expr".to_string(),
            expr: Some(Box::new(self.convert_expr(&ex))),
            ..Default::default()
        })
    }
}

fn flatten_use_tree(prefix: Vec<String>, tree: &syn::UseTree, out: &mut Vec<UseEntryAst>) {
    match tree {
        syn::UseTree::Path(p) => {
            let mut next = prefix;
            next.push(p.ident.to_string());
            flatten_use_tree(next, &p.tree, out);
        }
        syn::UseTree::Name(n) => {
            let mut path = prefix;
            path.push(n.ident.to_string());
            out.push(UseEntryAst {
                path,
                alias: None,
                is_glob: false,
            });
        }
        syn::UseTree::Rename(r) => {
            let mut path = prefix;
            path.push(r.ident.to_string());
            out.push(UseEntryAst {
                path,
                alias: Some(r.rename.to_string()),
                is_glob: false,
            });
        }
        syn::UseTree::Glob(_) => {
            out.push(UseEntryAst {
                path: prefix,
                alias: None,
                is_glob: true,
            });
        }
        syn::UseTree::Group(g) => {
            for item in &g.items {
                flatten_use_tree(prefix.clone(), item, out);
            }
        }
    }
}

fn item_attrs(item: &Item) -> Option<&[Attribute]> {
    match item {
        Item::Const(i) => Some(&i.attrs),
        Item::Enum(i) => Some(&i.attrs),
        Item::ExternCrate(i) => Some(&i.attrs),
        Item::Fn(i) => Some(&i.attrs),
        Item::ForeignMod(i) => Some(&i.attrs),
        Item::Impl(i) => Some(&i.attrs),
        Item::Macro(i) => Some(&i.attrs),
        Item::Mod(i) => Some(&i.attrs),
        Item::Static(i) => Some(&i.attrs),
        Item::Struct(i) => Some(&i.attrs),
        Item::Trait(i) => Some(&i.attrs),
        Item::TraitAlias(i) => Some(&i.attrs),
        Item::Type(i) => Some(&i.attrs),
        Item::Union(i) => Some(&i.attrs),
        Item::Use(i) => Some(&i.attrs),
        _ => None,
    }
}

fn is_cfg_test(attrs: &[Attribute]) -> bool {
    attrs.iter().any(|attr| {
        if !attr.path().is_ident("cfg") {
            return false;
        }
        let s = attr.meta.to_token_stream().to_string();
        s.contains("test")
    })
}

fn doc_line(attr: &Attribute) -> Option<String> {
    if !attr.path().is_ident("doc") {
        return None;
    }
    if let Meta::NameValue(nv) = &attr.meta {
        if let Expr::Lit(ExprLit { lit: Lit::Str(ls), .. }) = &nv.value {
            return Some(ls.value().trim().to_string());
        }
    }
    None
}

fn extract_docs(attrs: &[Attribute]) -> Vec<String> {
    let docs: Vec<String> = attrs.iter().filter_map(doc_line).collect();
    if docs.len() > 2 {
        vec![docs[0].clone(), docs[1].clone()]
    } else {
        docs
    }
}

fn convert_attr(attr: &Attribute, is_inner: bool) -> AttrAst {
    let path = attr
        .path()
        .segments
        .iter()
        .map(|s| s.ident.to_string())
        .collect::<Vec<_>>()
        .join("::");
    let args = match &attr.meta {
        Meta::List(ml) => compact_str(&ml.tokens.to_string(), 160),
        Meta::NameValue(nv) => compact_tokens(&nv.value, 120),
        Meta::Path(_) => String::new(),
    };
    AttrAst { path, args, is_inner }
}

fn extract_derives(attrs: &[Attribute]) -> Vec<String> {
    let mut out = Vec::new();
    for attr in attrs {
        if !attr.path().is_ident("derive") {
            continue;
        }
        let _ = attr.parse_nested_meta(|meta| {
            if let Some(last) = meta.path.segments.last() {
                out.push(last.ident.to_string());
            }
            Ok(())
        });
    }
    out
}

fn extract_serde(attrs: &[Attribute], derives: &[String]) -> Option<SerdeMeta> {
    let mut meta = SerdeMeta::default();
    for d in derives {
        if d == "Serialize" {
            meta.serialize = true;
        }
        if d == "Deserialize" {
            meta.deserialize = true;
        }
    }
    for attr in attrs {
        if !attr.path().is_ident("serde") {
            continue;
        }
        let _ = attr.parse_nested_meta(|nested| {
            let key = nested
                .path
                .segments
                .last()
                .map(|s| s.ident.to_string())
                .unwrap_or_default();
            match key.as_str() {
                "rename_all" => {
                    if let Ok(val) = nested.value() {
                        if let Ok(Lit::Str(ls)) = val.parse::<Lit>() {
                            meta.rename_all = Some(ls.value());
                        }
                    }
                }
                "tag" => {
                    if let Ok(val) = nested.value() {
                        if let Ok(Lit::Str(ls)) = val.parse::<Lit>() {
                            meta.tag = Some(ls.value());
                        }
                    }
                }
                "content" => {
                    if let Ok(val) = nested.value() {
                        if let Ok(Lit::Str(ls)) = val.parse::<Lit>() {
                            meta.content = Some(ls.value());
                        }
                    }
                }
                "rename" => {
                    if let Ok(val) = nested.value() {
                        if let Ok(Lit::Str(ls)) = val.parse::<Lit>() {
                            meta.rename = Some(ls.value());
                        }
                    }
                }
                "alias" => {
                    if let Ok(val) = nested.value() {
                        if let Ok(Lit::Str(ls)) = val.parse::<Lit>() {
                            meta.alias.push(ls.value());
                        }
                    }
                }
                "skip_serializing_if" => {
                    if let Ok(val) = nested.value() {
                        if let Ok(Lit::Str(ls)) = val.parse::<Lit>() {
                            meta.skip_serializing_if = Some(ls.value());
                        }
                    }
                }
                "with" => {
                    if let Ok(val) = nested.value() {
                        if let Ok(Lit::Str(ls)) = val.parse::<Lit>() {
                            meta.with = Some(ls.value());
                        }
                    }
                }
                "untagged" => meta.untagged = true,
                "default" => {
                    meta.default = true;
                    if let Ok(val) = nested.value() {
                        let _ = val.parse::<Lit>();
                    }
                }
                "deny_unknown_fields" => meta.deny_unknown_fields = true,
                "skip" | "skip_serializing" | "skip_deserializing" => meta.skip = true,
                "flatten" => meta.flatten = true,
                _ => {
                    if let Ok(val) = nested.value() {
                        let _ = val.parse::<proc_macro2::TokenStream>();
                    }
                }
            }
            Ok(())
        });
    }
    if meta.is_active() {
        Some(meta)
    } else {
        None
    }
}

fn is_const_block(expr: &Expr) -> bool {
    match expr {
        Expr::Const(_) => true,
        Expr::Paren(paren) => is_const_block(&paren.expr),
        Expr::Group(group) => is_const_block(&group.expr),
        _ => false,
    }
}

fn vis_str(vis: &Visibility) -> String {
    match vis {
        Visibility::Public(_) => "pub".to_string(),
        Visibility::Restricted(r) => format!("pub({})", compact_tokens(&r.path, 40)),
        Visibility::Inherited => String::new(),
    }
}

fn bound_to_string(b: &TypeParamBound) -> String {
    compact_tokens(b, 80)
}

fn member_str(m: &syn::Member) -> String {
    match m {
        syn::Member::Named(id) => id.to_string(),
        syn::Member::Unnamed(idx) => idx.index.to_string(),
    }
}

fn convert_lit(lit: &Lit) -> LitAst {
    match lit {
        Lit::Int(li) => LitAst {
            kind: "int".to_string(),
            value: li.base10_digits().to_string(),
            suffix: li.suffix().to_string(),
        },
        Lit::Float(lf) => LitAst {
            kind: "float".to_string(),
            value: lf.base10_digits().to_string(),
            suffix: lf.suffix().to_string(),
        },
        Lit::Str(ls) => LitAst {
            kind: "str".to_string(),
            value: ls.value(),
            suffix: String::new(),
        },
        Lit::ByteStr(lbs) => LitAst {
            kind: "byte_str".to_string(),
            value: lbs.value().iter().map(|b| b.to_string()).collect::<Vec<_>>().join(","),
            suffix: String::new(),
        },
        Lit::Char(lc) => LitAst {
            kind: "char".to_string(),
            value: lc.value().to_string(),
            suffix: String::new(),
        },
        Lit::Byte(lb) => LitAst {
            kind: "byte".to_string(),
            value: lb.value().to_string(),
            suffix: String::new(),
        },
        Lit::Bool(lb) => LitAst {
            kind: "bool".to_string(),
            value: if lb.value() { "true" } else { "false" }.to_string(),
            suffix: String::new(),
        },
        other => LitAst {
            kind: "other".to_string(),
            value: compact_tokens(other, 80),
            suffix: String::new(),
        },
    }
}

fn bin_op_str(op: &syn::BinOp) -> &'static str {
    match op {
        syn::BinOp::Add(_) => "+",
        syn::BinOp::Sub(_) => "-",
        syn::BinOp::Mul(_) => "*",
        syn::BinOp::Div(_) => "/",
        syn::BinOp::Rem(_) => "%",
        syn::BinOp::And(_) => "&&",
        syn::BinOp::Or(_) => "||",
        syn::BinOp::BitXor(_) => "^",
        syn::BinOp::BitAnd(_) => "&",
        syn::BinOp::BitOr(_) => "|",
        syn::BinOp::Shl(_) => "<<",
        syn::BinOp::Shr(_) => ">>",
        syn::BinOp::Eq(_) => "==",
        syn::BinOp::Lt(_) => "<",
        syn::BinOp::Le(_) => "<=",
        syn::BinOp::Ne(_) => "!=",
        syn::BinOp::Ge(_) => ">=",
        syn::BinOp::Gt(_) => ">",
        syn::BinOp::AddAssign(_) => "+=",
        syn::BinOp::SubAssign(_) => "-=",
        syn::BinOp::MulAssign(_) => "*=",
        syn::BinOp::DivAssign(_) => "/=",
        syn::BinOp::RemAssign(_) => "%=",
        syn::BinOp::BitXorAssign(_) => "^=",
        syn::BinOp::BitAndAssign(_) => "&=",
        syn::BinOp::BitOrAssign(_) => "|=",
        syn::BinOp::ShlAssign(_) => "<<=",
        syn::BinOp::ShrAssign(_) => ">>=",
        _ => "?",
    }
}

fn compact_tokens<T: ToTokens>(t: &T, limit: usize) -> String {
    compact_str(&t.to_token_stream().to_string(), limit)
}

fn compact_str(s: &str, limit: usize) -> String {
    let collapsed: String = s.split_whitespace().collect::<Vec<_>>().join(" ");
    if collapsed.chars().count() <= limit {
        collapsed
    } else {
        collapsed.chars().take(limit).collect::<String>() + "…"
    }
}
