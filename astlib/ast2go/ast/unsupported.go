package ast

import "fmt"

// RefuseBitCast returns an error if the source has from_bits() or to_bits(). It is for the
// generators that write an expression that they do not know as nothing.
func (a *JsonAst) RefuseBitCast() error {
	if a == nil {
		return nil
	}
	for i := range a.Node {
		if a.Node[i].NodeType == NodeTypeBitCast {
			return fmt.Errorf("from_bits() and to_bits() are not supported by this generator (line %d)", a.Node[i].Loc.Line)
		}
	}
	return nil
}
