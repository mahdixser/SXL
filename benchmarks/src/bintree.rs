enum Tree { Leaf, Node(Box<Tree>, Box<Tree>) }
fn make(d: i32) -> Tree {
    if d == 0 { return Tree::Leaf; }
    let l = make(d - 1);
    let r = make(d - 1);
    Tree::Node(Box::new(l), Box::new(r))
}
fn check(t: &Tree) -> i64 {
    match t {
        Tree::Leaf => 1,
        Tree::Node(l, r) => 1 + check(l) + check(r),
    }
}
fn main() {
    let c1 = check(&make(16));
    let c2 = check(&make(16));
    println!("{}\n{}", c1, c2);
}
