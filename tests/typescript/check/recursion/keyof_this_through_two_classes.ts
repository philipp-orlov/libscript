class Record1<Fields = any> {
    public created!: Date;
}
type Own<T> = Omit<T, keyof Record1>;
class Auto<T> extends Record1<Own<T>> {}
class Person extends Auto<Person> {
    public age!: number;
    first() {
        let key: keyof this = "created";
        return key;
    }
}
