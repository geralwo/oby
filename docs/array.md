# Array Primitive in OBY

For Oby 0.9 cleanup and `ref<T>` storage semantics, see [memory](memory.md).

The `Array` type in OBY is a dynamic, generic array primitive designed for the virtual machine. It provides a flexible way to store and manipulate collections of data.

## Structure

The `Array` struct is defined in `include/core/array.h`:

```c
typedef struct {
    Obj    base;   /* kind = OBJ_ARRAY; flags = OBJ_F_FIXED | OBJ_F_OWNED | ... */
    size_t length;
    size_t capacity;
    size_t size_of_element;
    void  *buffer;
} Array;
```

### Fields
- **`base`**: The shared heap header (`core/object.h`). Its `flags` word is the array's behavior bits (`OBJ_F_FIXED`, `OBJ_F_OWNED`, `OBJ_F_READONLY`, `OBJ_F_SCRATCH`).
- **`length`**: The number of elements currently stored in the array.
- **`capacity`**: The total number of elements the array can hold before needing to reallocate.
- **`size_of_element`**: The size (in bytes) of each element. This allows the array to be generic, storing any data type.
- **`buffer`**: A heap-allocated pointer to the raw data.

## Design Philosophy

1.  **Genericity**: By storing `size_of_element`, the array can handle any data type (integers, pointers, custom structs) without needing to know the type at compile time.
2.  **Efficiency**: The array uses an amortized $O(1)$ growth strategy (doubling capacity when full), similar to `std::vector` in C++ or `list` in Python.
3.  **Memory Safety**: The array manages its own memory buffer. When an array is destroyed, it automatically frees its internal buffer if the `OBJ_F_OWNED` flag is set.

## Usage

### Lifecycle
- **Creation**: Use `array_new(size_of_element)` to create a new, empty array.
- **Destruction**: Use `array_destroy()` to free both the array struct and its internal buffer.

### Manipulation
- **Adding**: Use `array_push()` to add an element to the end.
- **Accessing**: Use `array_get()` to retrieve a pointer to an element at a specific index.
- **Iteration**: For optimal performance and safety, use the `array_foreach` macro:
  ```c
  array_foreach(my_array, int, val, it) {
      printf("Element: %d\n", *val);
  }
  ```

### Bulk Operations
- **Appending**: `array_append()` allows adding multiple elements at once.
- **Copying/Cloning**: `array_copy()` and `array_clone()` provide efficient ways to duplicate arrays.

## Future Considerations
- **GC Integration**: An Array is a heap value like any other (an `Obj` header, kind `OBJ_ARRAY`), so a GC would find it through the same header.
- **Slicing**: Future updates may include support for views/slices into existing arrays to avoid unnecessary copies.

## Script ownership and C storage

Script `T[]` arrays destroy owned heap elements using shared compiler metadata;
`ref<T>[]` arrays release storage only. Reads reference elements, and
`move array[index]` extracts ownership and clears the slot without changing
length. `array_destroy` and the raw C array operations manage buffers only;
host code needing recursive destruction must call `ob_destroy` with a schema.
See [memory](memory.md).
