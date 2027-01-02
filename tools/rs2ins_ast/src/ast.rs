use serde::{Deserialize, Serialize};

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct CrateAst {
    pub schema_version: u32,
    pub name: String,
    pub root: String,
    pub is_macro_expanded: bool,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub deps: Vec<CargoDepAst>,
    pub modules: Vec<ModuleAst>,
    pub stats: AstStats,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct CargoDepAst {
    pub name: String,
    pub dep_kind: String, // "workspace" | "path" | "git" | "registry"
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub path: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub version: Option<String>,
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub optional: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct AstStats {
    pub module_count: usize,
    pub item_count: usize,
    pub struct_count: usize,
    pub enum_count: usize,
    pub trait_count: usize,
    pub impl_count: usize,
    pub fn_count: usize,
    pub async_fn_count: usize,
    pub const_count: usize,
    pub type_alias_count: usize,
    pub extern_block_count: usize,
    pub unsafe_count: usize,
    pub serde_type_count: usize,
    pub generic_item_count: usize,
    pub skipped_cfg_test_count: usize,
    pub macro_call_count: usize,
    pub parse_error_count: usize,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct ModuleAst {
    pub path: String,
    pub file: String,
    pub is_mod_rs: bool,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub docs: Vec<String>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub attrs: Vec<AttrAst>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub uses: Vec<UseAst>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub submods: Vec<String>,
    pub items: Vec<ItemAst>,
    pub markers: ModuleMarkers,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub parse_error: Option<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct ModuleMarkers {
    pub has_unsafe: bool,
    pub has_extern_c: bool,
    pub has_async: bool,
    pub has_tokio: bool,
    pub has_refcell: bool,
    pub has_rc: bool,
    pub has_arc: bool,
    pub has_mutex: bool,
    pub has_serde: bool,
    pub has_gpui: bool,
    pub has_cfg_test: bool,
    pub has_traits: bool,
    pub has_dyn_trait: bool,
    pub has_generics: bool,
    pub has_thread_local: bool,
    pub unsafe_count: usize,
    pub extern_count: usize,
    pub async_count: usize,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct AttrAst {
    pub path: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub args: String,
    pub is_inner: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct UseEntryAst {
    pub path: Vec<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub alias: Option<String>,
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub is_glob: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct UseAst {
    pub vis: String,
    pub tree: String,
    pub is_glob: bool,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub entries: Vec<UseEntryAst>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct SerdeMeta {
    pub serialize: bool,
    pub deserialize: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub rename_all: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub tag: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub content: Option<String>,
    pub untagged: bool,
    pub default: bool,
    pub deny_unknown_fields: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub rename: Option<String>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub alias: Vec<String>,
    pub skip: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub skip_serializing_if: Option<String>,
    pub flatten: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub with: Option<String>,
}

impl SerdeMeta {
    pub fn is_active(&self) -> bool {
        self.serialize
            || self.deserialize
            || self.rename_all.is_some()
            || self.tag.is_some()
            || self.content.is_some()
            || self.untagged
            || self.default
            || self.deny_unknown_fields
            || self.rename.is_some()
            || !self.alias.is_empty()
            || self.skip
            || self.skip_serializing_if.is_some()
            || self.flatten
            || self.with.is_some()
    }
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct GenericsAst {
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub params: Vec<GenericParamAst>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub where_preds: Vec<String>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub callable_bounds: Vec<CallableBoundAst>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct CallableBoundAst {
    pub name: String,
    pub ty: TypeAst,
}

impl GenericsAst {
    pub fn is_empty(&self) -> bool {
        self.params.is_empty() && self.where_preds.is_empty()
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct GenericParamAst {
    pub kind: String,
    pub name: String,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub bounds: Vec<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub default: Option<TypeAst>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub const_ty: Option<TypeAst>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct FieldAst {
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub name: Option<String>,
    pub vis: String,
    pub ty: TypeAst,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub docs: Vec<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub serde: Option<SerdeMeta>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct VariantAst {
    pub name: String,
    pub fields_kind: String,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub fields: Vec<FieldAst>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub discriminant: Option<ExprAst>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub docs: Vec<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub serde: Option<SerdeMeta>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct FnParamAst {
    pub kind: String, // "self" | "typed"
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub name: String,
    pub is_mut: bool,
    pub is_ref: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub ty: Option<TypeAst>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub pat: Option<PatAst>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct FnSigAst {
    pub name: String,
    pub generics: GenericsAst,
    pub params: Vec<FnParamAst>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub ret: Option<TypeAst>,
    pub is_async: bool,
    pub is_unsafe: bool,
    pub is_const: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub abi: Option<String>,
    pub variadic: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum ItemAst {
    Struct {
        name: String,
        vis: String,
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        docs: Vec<String>,
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        derives: Vec<String>,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        serde: Option<SerdeMeta>,
        generics: GenericsAst,
        fields_kind: String,
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        fields: Vec<FieldAst>,
        cfg_test: bool,
    },
    Enum {
        name: String,
        vis: String,
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        docs: Vec<String>,
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        derives: Vec<String>,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        serde: Option<SerdeMeta>,
        generics: GenericsAst,
        variants: Vec<VariantAst>,
        cfg_test: bool,
    },
    Trait {
        name: String,
        vis: String,
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        docs: Vec<String>,
        generics: GenericsAst,
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        supertraits: Vec<String>,
        items: Vec<TraitItemAst>,
        is_unsafe: bool,
    },
    Impl {
        generics: GenericsAst,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        trait_path: Option<TypeAst>,
        self_ty: TypeAst,
        items: Vec<ImplItemAst>,
        is_unsafe: bool,
        is_negative: bool,
    },
    Fn {
        vis: String,
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        docs: Vec<String>,
        sig: FnSigAst,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        body: Option<BlockAst>,
        cfg_test: bool,
    },
    Const {
        name: String,
        vis: String,
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        docs: Vec<String>,
        ty: TypeAst,
        value: ExprAst,
        is_static: bool,
        is_mut: bool,
        cfg_test: bool,
    },
    TypeAlias {
        name: String,
        vis: String,
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        docs: Vec<String>,
        generics: GenericsAst,
        ty: TypeAst,
    },
    ExternBlock {
        abi: String,
        items: Vec<ForeignItemAst>,
        is_unsafe: bool,
    },
    Mod {
        name: String,
        vis: String,
        is_inline: bool,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        items: Option<Vec<ItemAst>>,
        cfg_test: bool,
    },
    Use {
        vis: String,
        tree: String,
        is_glob: bool,
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        entries: Vec<UseEntryAst>,
    },
    MacroDef {
        name: String,
        vis: String,
        raw: String,
    },
    MacroCall {
        path: String,
        tokens: String,
        #[serde(default, skip_serializing_if = "String::is_empty")]
        macro_ns: String,
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        parsed_items: Vec<ItemAst>,
    },
    Unsupported {
        syn_kind: String,
        raw: String,
    },
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum TraitItemAst {
    Fn {
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        docs: Vec<String>,
        sig: FnSigAst,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        default_body: Option<BlockAst>,
    },
    Type {
        name: String,
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        bounds: Vec<String>,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        default: Option<TypeAst>,
    },
    Const {
        name: String,
        ty: TypeAst,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        default: Option<ExprAst>,
    },
    Other {
        raw: String,
    },
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum ImplItemAst {
    Fn {
        vis: String,
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        docs: Vec<String>,
        sig: FnSigAst,
        body: BlockAst,
    },
    Const {
        name: String,
        vis: String,
        ty: TypeAst,
        value: ExprAst,
    },
    Type {
        name: String,
        generics: GenericsAst,
        ty: TypeAst,
    },
    Other {
        raw: String,
    },
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum ForeignItemAst {
    Fn {
        vis: String,
        #[serde(default, skip_serializing_if = "Vec::is_empty")]
        docs: Vec<String>,
        sig: FnSigAst,
    },
    Static {
        name: String,
        vis: String,
        ty: TypeAst,
        is_mut: bool,
    },
    Type {
        name: String,
        vis: String,
    },
    Other {
        raw: String,
    },
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct TypeAst {
    pub kind: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub name: String,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub path: Vec<String>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub args: Vec<TypeAst>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub elem: Option<Box<TypeAst>>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub elems: Vec<TypeAst>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub ret: Option<Box<TypeAst>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub len: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub len_expr: Option<Box<ExprAst>>,
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub is_mut: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub lifetime: Option<String>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub trait_bounds: Vec<String>,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub smart_ptr: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub raw: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct BlockAst {
    pub stmts: Vec<StmtAst>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum StmtAst {
    Let {
        pat: PatAst,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        ty: Option<TypeAst>,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        init: Option<ExprAst>,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        diverge: Option<BlockAst>,
    },
    Item {
        item: Box<ItemAst>,
    },
    Expr {
        expr: ExprAst,
        has_semi: bool,
    },
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct PatAst {
    pub kind: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub name: String,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub path: Vec<String>,
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub is_mut: bool,
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub is_ref: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub lit: Option<LitAst>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub elems: Vec<PatAst>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub fields: Vec<FieldPatAst>,
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub rest: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub subpat: Option<Box<PatAst>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub start: Option<Box<ExprAst>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub end: Option<Box<ExprAst>>,
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub inclusive: bool,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub raw: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct FieldPatAst {
    pub name: String,
    pub pat: PatAst,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct LitAst {
    pub kind: String, // "int" | "float" | "str" | "byte_str" | "char" | "byte" | "bool" | "other"
    pub value: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub suffix: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct ExprAst {
    pub kind: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub lit: Option<LitAst>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub path: Vec<String>,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub name: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub op: String,
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub is_mut: bool,
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub is_async: bool,
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub is_move: bool,
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub inclusive: bool,
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub repeat_const: bool,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub const_args: Vec<ExprAst>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub receiver: Option<Box<ExprAst>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub expr: Option<Box<ExprAst>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub left: Option<Box<ExprAst>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub right: Option<Box<ExprAst>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub cond: Option<Box<ExprAst>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub pat: Option<Box<PatAst>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub ty: Option<TypeAst>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub turbofish: Vec<TypeAst>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub args: Vec<ExprAst>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub params: Vec<FnParamAst>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub block: Option<BlockAst>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub then_branch: Option<BlockAst>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub else_branch: Option<Box<ExprAst>>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub arms: Vec<MatchArmAst>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub fields: Vec<FieldValueAst>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub rest: Option<Box<ExprAst>>,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub macro_name: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub macro_tokens: String,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub macro_items: Vec<ItemAst>,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub raw: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct MatchArmAst {
    pub pat: PatAst,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub guard: Option<ExprAst>,
    pub body: ExprAst,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct FieldValueAst {
    pub name: String,
    pub value: ExprAst,
}
