# Inline C arrays

Bindgen represents fixed C array fields with existing inline packed storage:

```oby
Float4 := struct float[4]
Coefficients := struct { Float4 values }
```

The generated helper names are deterministic `CArray_...` names. Identical C
array layouts share a helper. Arrays remain inline inside their parent record;
managed `T[]` and fixed-length managed `T[n]` are not substituted for C arrays.

Nested arrays and arrays of inline structs use nested packed helpers. Plain
`char[N]` fields use byte storage, preserving all byte values independently of
the target's signed interpretation of a scalar C char. Scalar char arguments
use the pinned target's int8/byte scalar mapping.

Field order, element stride, size and alignment are checked against Clang's C
layout. Native descriptors and libffi represent these helpers as nested structs
with the same layout. C fixtures verify aggregate argument/result classification,
including small float arrays returned in SSE registers, large nested records,
pointer mutation and named namespaces. No adapter library is generated.

Values copy with their parent inline record. Existing packed indexing accepts
compile-time indices, such as `device.lensDistortionValues[3]`. General dynamic
foreign-buffer views remain separate work. Inline pointer elements use ordinary
`struct ref<T>[N]` packed storage, preserving pointer alignment and ABI descriptors.
Function-pointer elements similarly preserve their cfunc signature. Flexible
arrays, variable-length arrays and layouts beyond the metadata budget are rejected.

The pinned raylib probes cover `VrDeviceInfo`, `VrStereoConfig` and `BoneInfo`.
See [the C oracle and relocation tests](../tests/inline_array_ffi_test.py).
